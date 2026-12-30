#include "gw_dns.h"

#include <string.h>

#define DNS_HEADER_SIZE   12U
#define DNS_NAME_MAX      255U
#define DNS_LABEL_MAX     63U
#define DNS_TYPE_A        1U
#define DNS_TYPE_ANY      255U
#define DNS_CLASS_IN      1U
#define DNS_TTL_SECONDS   60U

static uint16_t read_u16(const uint8_t *data)
{
    return (uint16_t)((data[0] << 8) | data[1]);
}

size_t gw_dns_build_reply(const uint8_t *query, size_t query_length,
                          const uint8_t ipv4[4], uint8_t *reply,
                          size_t reply_capacity)
{
    if (query == NULL || ipv4 == NULL || reply == NULL
            || query_length < DNS_HEADER_SIZE
            || query_length > GW_DNS_QUERY_MAX) {
        return 0;
    }
    /* QR must be 0 (a query) and the opcode 0 (a standard query). */
    if ((query[2] & 0xF8) != 0 || read_u16(query + 4) != 1) {
        return 0;
    }

    /* The question name: plain labels only, no compression in a query. */
    size_t offset = DNS_HEADER_SIZE;
    size_t name_length = 0;
    for (;;) {
        if (offset >= query_length) {
            return 0;
        }
        const uint8_t label = query[offset];
        if (label == 0) {
            offset++;
            break;
        }
        if (label > DNS_LABEL_MAX) {
            return 0;
        }
        name_length += (size_t)label + 1U;
        if (name_length > DNS_NAME_MAX) {
            return 0;
        }
        offset += (size_t)label + 1U;
    }
    if (query_length - offset < 4U) {
        return 0;
    }
    const uint16_t qtype = read_u16(query + offset);
    const uint16_t qclass = read_u16(query + offset + 2U);
    const size_t question_end = offset + 4U;

    const int answer = qclass == DNS_CLASS_IN
        && (qtype == DNS_TYPE_A || qtype == DNS_TYPE_ANY);
    const size_t reply_length =
        question_end + (answer ? GW_DNS_ANSWER_SIZE : 0U);
    if (reply_length > reply_capacity) {
        return 0;
    }

    memcpy(reply, query, question_end);
    /* QR and AA set, RD copied, RA clear; NOERROR. */
    reply[2] = (uint8_t)(0x84U | (query[2] & 0x01U));
    reply[3] = 0;
    reply[6] = 0;
    reply[7] = answer ? 1U : 0U;          /* ANCOUNT */
    reply[8] = 0;
    reply[9] = 0;                         /* NSCOUNT */
    reply[10] = 0;
    reply[11] = 0;                        /* ARCOUNT: EDNS not echoed */

    if (answer) {
        uint8_t *record = reply + question_end;
        record[0] = 0xC0;                 /* pointer to the question name */
        record[1] = DNS_HEADER_SIZE;
        record[2] = 0;
        record[3] = DNS_TYPE_A;
        record[4] = 0;
        record[5] = DNS_CLASS_IN;
        record[6] = 0;
        record[7] = 0;
        record[8] = 0;
        record[9] = DNS_TTL_SECONDS;
        record[10] = 0;
        record[11] = 4;
        memcpy(record + 12, ipv4, 4);
    }
    return reply_length;
}
