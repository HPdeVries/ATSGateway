#include <stdio.h>
#include <string.h>

#include "gw_dns.h"

static int failures;

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        failures++; \
    } \
} while (0)

static const uint8_t IP[4] = {192, 168, 4, 1};

/* Query for name with qtype, RD set, optional EDNS OPT record. */
static size_t make_query(uint8_t *out, const char *name, uint16_t qtype,
                         int edns)
{
    size_t n = 0;
    const uint8_t header[12] = {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0,
                                0, (uint8_t)(edns ? 1 : 0)};
    memcpy(out, header, sizeof(header));
    n = sizeof(header);
    const char *label = name;
    while (*label != '\0') {
        const char *dot = strchr(label, '.');
        const size_t length = dot != NULL ? (size_t)(dot - label)
                                          : strlen(label);
        out[n++] = (uint8_t)length;
        memcpy(out + n, label, length);
        n += length;
        label += length;
        if (*label == '.') {
            label++;
        }
    }
    out[n++] = 0;
    out[n++] = (uint8_t)(qtype >> 8);
    out[n++] = (uint8_t)qtype;
    out[n++] = 0;
    out[n++] = 1;
    if (edns) {
        const uint8_t opt[11] = {0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, 0};
        memcpy(out + n, opt, sizeof(opt));
        n += sizeof(opt);
    }
    return n;
}

static void test_a_query_answers_with_the_ap_address(void)
{
    uint8_t query[128];
    uint8_t reply[160];
    const size_t length = make_query(query, "captive.apple.com", 1, 0);
    const size_t reply_length =
        gw_dns_build_reply(query, length, IP, reply, sizeof(reply));

    CHECK(reply_length == length + GW_DNS_ANSWER_SIZE);
    CHECK(reply[0] == 0x12 && reply[1] == 0x34);
    CHECK(reply[2] == 0x85);            /* QR, AA, RD copied */
    CHECK(reply[3] == 0x00);            /* NOERROR */
    CHECK(reply[5] == 1 && reply[7] == 1 && reply[9] == 0 && reply[11] == 0);
    CHECK(memcmp(reply + 12, query + 12, length - 12) == 0);
    const uint8_t *answer = reply + length;
    const uint8_t expected[GW_DNS_ANSWER_SIZE] = {
        0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
    CHECK(memcmp(answer, expected, sizeof(expected)) == 0);
}

static void test_aaaa_query_gets_no_answer(void)
{
    uint8_t query[128];
    uint8_t reply[160];
    const size_t length = make_query(query, "example.com", 28, 0);
    const size_t reply_length =
        gw_dns_build_reply(query, length, IP, reply, sizeof(reply));
    CHECK(reply_length == length);
    CHECK((reply[3] & 0x0F) == 0);
    CHECK(reply[7] == 0);
}

static void test_edns_record_is_not_echoed(void)
{
    uint8_t query[128];
    uint8_t reply[160];
    const size_t length = make_query(query, "a.b", 1, 1);
    const size_t reply_length =
        gw_dns_build_reply(query, length, IP, reply, sizeof(reply));
    CHECK(reply_length == length - 11 + GW_DNS_ANSWER_SIZE);
    CHECK(reply[11] == 0);
}

static void test_bad_packets_are_dropped(void)
{
    uint8_t query[128];
    uint8_t reply[160];
    size_t length = make_query(query, "example.com", 1, 0);

    CHECK(gw_dns_build_reply(query, 11, IP, reply, sizeof(reply)) == 0);
    CHECK(gw_dns_build_reply(query, length - 1, IP, reply,
                             sizeof(reply)) == 0);
    CHECK(gw_dns_build_reply(query, length, IP, reply, length) == 0);

    query[2] |= 0x80;                   /* a response */
    CHECK(gw_dns_build_reply(query, length, IP, reply, sizeof(reply)) == 0);
    query[2] &= 0x7F;

    query[2] |= 0x08;                   /* opcode 1 */
    CHECK(gw_dns_build_reply(query, length, IP, reply, sizeof(reply)) == 0);
    query[2] &= (uint8_t)~0x78;

    query[5] = 2;                       /* two questions */
    CHECK(gw_dns_build_reply(query, length, IP, reply, sizeof(reply)) == 0);
    query[5] = 1;

    query[12] = 0xC0;                   /* compression pointer */
    CHECK(gw_dns_build_reply(query, length, IP, reply, sizeof(reply)) == 0);

    query[12] = 64;                     /* label too long */
    CHECK(gw_dns_build_reply(query, length, IP, reply, sizeof(reply)) == 0);

    length = make_query(query, "example.com", 1, 0);
    query[12] = 40;                     /* label runs past the packet */
    CHECK(gw_dns_build_reply(query, length, IP, reply, sizeof(reply)) == 0);

    CHECK(gw_dns_build_reply(NULL, length, IP, reply, sizeof(reply)) == 0);
}

static void test_name_longer_than_255_is_dropped(void)
{
    uint8_t query[600];
    uint8_t reply[700];
    size_t n = 12;
    memset(query, 0, 12);
    query[5] = 1;
    for (int i = 0; i < 5; i++) {        /* 5 * 64 = 320 bytes of name */
        query[n++] = 63;
        memset(query + n, 'a', 63);
        n += 63;
    }
    query[n++] = 0;
    query[n++] = 0; query[n++] = 1; query[n++] = 0; query[n++] = 1;
    CHECK(gw_dns_build_reply(query, n, IP, reply, sizeof(reply)) == 0);
}

int main(void)
{
    test_a_query_answers_with_the_ap_address();
    test_aaaa_query_gets_no_answer();
    test_edns_record_is_not_echoed();
    test_bad_packets_are_dropped();
    test_name_longer_than_255_is_dropped();
    if (failures != 0) {
        printf("FAIL  gw_dns (%d)\n", failures);
        return 1;
    }
    printf("PASS  gw_dns\n");
    return 0;
}
