#include <string.h>

#include "ats_wireless_master.h"
#include "test_util.h"

static void build_peer(ats_pairing_peer_t *peer, unsigned index)
{
    memset(peer, 0, sizeof(*peer));
    snprintf(peer->device_id, sizeof(peer->device_id), "peer-%u", index);
    snprintf(peer->name, sizeof(peer->name), "Peer %u", index);
    snprintf(peer->certificate_pem, sizeof(peer->certificate_pem),
             "-----BEGIN CERTIFICATE-----\nCERT%u\n"
             "-----END CERTIFICATE-----\n", index);
    for (size_t byte = 0; byte < sizeof(peer->fingerprint); ++byte) {
        peer->fingerprint[byte] = (uint8_t)(index * 31U + byte + 1U);
    }
    peer->enabled = true;
}

static void test_certificate_identity_binding(void)
{
    ats_pairing_peer_t peers[3];
    for (unsigned index = 0; index < 3U; ++index) {
        build_peer(&peers[index], index);
    }
    peers[1].enabled = false;
    peers[2].enabled = false;
    peers[2].revoked = true;

    size_t index = 99U;
    EXPECT(ats_wireless_master_authorize_peer(
        peers, 3U, peers[0].fingerprint, "peer-0", &index)
        == ATS_WIRELESS_PEER_AUTHORIZED);
    EXPECT(index == 0U);
    EXPECT(ats_wireless_master_authorize_peer(
        peers, 3U, peers[0].fingerprint, "peer-forged", NULL)
        == ATS_WIRELESS_PEER_ID_MISMATCH);
    EXPECT(ats_wireless_master_authorize_peer(
        peers, 3U, peers[1].fingerprint, "peer-1", NULL)
        == ATS_WIRELESS_PEER_DISABLED);
    EXPECT(ats_wireless_master_authorize_peer(
        peers, 3U, peers[2].fingerprint, "peer-2", NULL)
        == ATS_WIRELESS_PEER_REVOKED);

    uint8_t unknown[ATS_PAIRING_FINGERPRINT_SIZE] = {0};
    EXPECT(ats_wireless_master_authorize_peer(
        peers, 3U, unknown, "peer-0", NULL)
        == ATS_WIRELESS_PEER_UNKNOWN);
}

static void test_truststore_contains_only_enabled_peers(void)
{
    ats_pairing_peer_t peers[4];
    for (unsigned index = 0; index < 4U; ++index) {
        build_peer(&peers[index], index);
    }
    peers[1].enabled = false;
    peers[2].enabled = false;
    peers[2].revoked = true;

    char truststore[4096];
    size_t length = 0U;
    EXPECT(ats_wireless_master_build_truststore(
        peers, 4U, truststore, sizeof(truststore), &length));
    EXPECT(length == strlen(truststore) + 1U);
    EXPECT(strstr(truststore, "CERT0") != NULL);
    EXPECT(strstr(truststore, "CERT1") == NULL);
    EXPECT(strstr(truststore, "CERT2") == NULL);
    EXPECT(strstr(truststore, "CERT3") != NULL);

    size_t failed_length = 42U;
    EXPECT(!ats_wireless_master_build_truststore(
        peers, 4U, truststore, length - 1U, &failed_length));
    EXPECT(failed_length == 0U);

    EXPECT(ats_wireless_master_build_truststore(
        NULL, 0U, truststore, sizeof(truststore), &length));
    EXPECT(length == 1U);
    EXPECT(truststore[0] == '\0');
}

int main(void)
{
    test_certificate_identity_binding();
    test_truststore_contains_only_enabled_peers();
    return test_summary("test_ats_wireless_master");
}
