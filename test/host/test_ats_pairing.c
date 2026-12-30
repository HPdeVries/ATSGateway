#include <stdio.h>
#include <string.h>

#include "ats_pairing.h"
#include "test_util.h"

static const char k_certificate[] =
    "-----BEGIN CERTIFICATE-----\n"
    "VGhpcyBpcyBhIGJvdW5kZWQgdGVzdCBjZXJ0aWZpY2F0ZS4=\n"
    "-----END CERTIFICATE-----\n";

static void build_peer(ats_pairing_peer_t *peer, unsigned index)
{
    memset(peer, 0, sizeof(*peer));
    snprintf(peer->device_id, sizeof(peer->device_id), "panel-%u", index);
    snprintf(peer->name, sizeof(peer->name), "Paneel %u", index);
    memcpy(peer->certificate_pem, k_certificate, sizeof(k_certificate));
    for (size_t byte = 0; byte < sizeof(peer->fingerprint); ++byte) {
        peer->fingerprint[byte] = (uint8_t)(index * 17U + byte + 1U);
    }
    peer->enabled = true;
    peer->last_seen = UINT64_C(0x1020304050607080) + index;
    peer->protocol_major = 1U;
    peer->protocol_minor = (uint16_t)index;
    peer->capabilities = UINT32_C(0xA5000000) | index;
}

static void expect_peer_equal(const ats_pairing_peer_t *expected,
                              const ats_pairing_peer_t *actual)
{
    EXPECT(strcmp(actual->device_id, expected->device_id) == 0);
    EXPECT(strcmp(actual->name, expected->name) == 0);
    EXPECT(strcmp(actual->certificate_pem, expected->certificate_pem) == 0);
    EXPECT(memcmp(actual->fingerprint, expected->fingerprint,
                  sizeof(actual->fingerprint)) == 0);
    EXPECT(actual->enabled == expected->enabled);
    EXPECT(actual->revoked == expected->revoked);
    EXPECT(actual->last_seen == expected->last_seen);
    EXPECT(actual->protocol_major == expected->protocol_major);
    EXPECT(actual->protocol_minor == expected->protocol_minor);
    EXPECT(actual->capabilities == expected->capabilities);
}

static size_t encode_peer(const ats_pairing_peer_t *peer, uint8_t *encoded)
{
    size_t length = 0U;
    EXPECT(ats_pairing_peer_encode(
        peer, encoded, ATS_PAIRING_PEER_RECORD_MAX_ENCODED, &length));
    EXPECT(length > 0U);
    return length;
}

static void test_roundtrip(void)
{
    ats_pairing_peer_t expected;
    build_peer(&expected, 3U);
    uint8_t encoded[ATS_PAIRING_PEER_RECORD_MAX_ENCODED];
    const size_t length = encode_peer(&expected, encoded);

    ats_pairing_peer_t decoded;
    memset(&decoded, 0xA5, sizeof(decoded));
    EXPECT(ats_pairing_peer_decode(encoded, length, &decoded));
    expect_peer_equal(&expected, &decoded);

    expected.enabled = false;
    expected.revoked = true;
    const size_t revoked_length = encode_peer(&expected, encoded);
    EXPECT(ats_pairing_peer_decode(encoded, revoked_length, &decoded));
    expect_peer_equal(&expected, &decoded);
}

static void test_corruption_and_truncation(void)
{
    ats_pairing_peer_t peer;
    build_peer(&peer, 1U);
    uint8_t encoded[ATS_PAIRING_PEER_RECORD_MAX_ENCODED];
    const size_t length = encode_peer(&peer, encoded);
    ats_pairing_peer_t decoded;

    for (size_t position = 0; position < length; ++position) {
        encoded[position] ^= 0x01U;
        EXPECT(!ats_pairing_peer_decode(encoded, length, &decoded));
        encoded[position] ^= 0x01U;
    }
    for (size_t truncated = 0; truncated < length; ++truncated) {
        EXPECT(!ats_pairing_peer_decode(encoded, truncated, &decoded));
    }
    EXPECT(!ats_pairing_peer_decode(
        encoded, ATS_PAIRING_PEER_RECORD_MAX_ENCODED + 1U, &decoded));
}

static void test_bounds_and_validation(void)
{
    ats_pairing_peer_t peer;
    build_peer(&peer, 2U);
    uint8_t encoded[ATS_PAIRING_PEER_RECORD_MAX_ENCODED];
    size_t length = encode_peer(&peer, encoded);
    size_t failed_length = 42U;
    EXPECT(!ats_pairing_peer_encode(
        &peer, encoded, length - 1U, &failed_length));
    EXPECT(failed_length == 0U);

    peer.revoked = true;
    EXPECT(!ats_pairing_peer_encode(
        &peer, encoded, sizeof(encoded), &failed_length));
    peer.revoked = false;
    memset(peer.device_id, 'x', sizeof(peer.device_id));
    EXPECT(!ats_pairing_peer_encode(
        &peer, encoded, sizeof(encoded), &failed_length));
}

static void test_eight_peer_budget(void)
{
    size_t actual_blob_entries = 0U;
    for (unsigned index = 0; index < ATS_PAIRING_MAX_PEERS; ++index) {
        ats_pairing_peer_t peer;
        build_peer(&peer, index);
        uint8_t encoded[ATS_PAIRING_PEER_RECORD_MAX_ENCODED];
        const size_t length = encode_peer(&peer, encoded);
        ats_pairing_peer_t decoded;
        EXPECT(ats_pairing_peer_decode(encoded, length, &decoded));
        expect_peer_equal(&peer, &decoded);
        actual_blob_entries += (length + 31U) / 32U + 2U;
    }
    EXPECT(actual_blob_entries < ATS_PAIRING_MEASURED_FREE_NVS_ENTRIES);
    EXPECT(ATS_PAIRING_WORST_CASE_NVS_ENTRIES
           < ATS_PAIRING_MEASURED_FREE_NVS_ENTRIES);
}

int main(void)
{
    test_roundtrip();
    test_corruption_and_truncation();
    test_bounds_and_validation();
    test_eight_peer_budget();
    return test_summary("test_ats_pairing");
}
