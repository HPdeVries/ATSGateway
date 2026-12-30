#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Captive-portal DNS: every name resolves to the setup access point. Pure
 * logic, no ESP-IDF, so the host tests in test/host can pin it down.
 */

/* Longest query accepted (and so the largest reply buffer needed:
 * query + GW_DNS_ANSWER_SIZE). Plain DNS over UDP stops at 512 bytes. */
#define GW_DNS_QUERY_MAX   512U
#define GW_DNS_ANSWER_SIZE 16U

/*
 * Build the reply to one DNS query. A standard query with exactly one
 * question gets a NOERROR, authoritative reply that repeats the question;
 * an A (or ANY) question in class IN gets one answer, ipv4 (4 bytes in
 * network order) with a 60 s TTL, every other type gets no answer so the
 * client falls back to A. Additional records (EDNS) are not echoed.
 * Returns the reply length, or 0 to drop the packet: a response, a
 * non-query opcode, a question count other than one, a malformed or
 * compressed name, a truncated packet or a reply that does not fit.
 */
size_t gw_dns_build_reply(const uint8_t *query, size_t query_length,
                          const uint8_t ipv4[4], uint8_t *reply,
                          size_t reply_capacity);
