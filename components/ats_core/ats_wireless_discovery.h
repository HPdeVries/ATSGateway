#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_pairing.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_WIRELESS_DISCOVERY_MAX_RESULTS 8U
#define ATS_WIRELESS_DISCOVERY_HOST_CAPACITY 64U
#define ATS_WIRELESS_DISCOVERY_NAME_CAPACITY 64U
#define ATS_WIRELESS_DISCOVERY_DEFAULT_PAIRING_PORT 4478U

typedef struct {
    const char *key;
    const uint8_t *value;
    size_t value_length;
} ats_wireless_discovery_txt_t;

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_WIRELESS_DISCOVERY_NAME_CAPACITY];
    uint16_t protocol_major;
    uint16_t protocol_minor;
    uint16_t pairing_port;
    bool pairable;
    bool multi_slave;
    bool compatible;
} ats_wireless_discovery_announcement_t;

#define ATS_WIRELESS_DISCOVERY_ADDRESS_CAPACITY 16U

typedef struct {
    ats_wireless_discovery_announcement_t announcement;
    char hostname[ATS_WIRELESS_DISCOVERY_HOST_CAPACITY];
    /* Dotted-quad from the A record the browse already carried. Resolving
     * "<host>.local" again through getaddrinfo() is a second mDNS round trip
     * that fails whenever the cache is cold, which is exactly the state a
     * panel is in right after a reboot. Empty when no IPv4 address was seen. */
    char address[ATS_WIRELESS_DISCOVERY_ADDRESS_CAPACITY];
    uint16_t port;
} ats_wireless_discovery_result_t;

/** The address to connect to: the A record when known, else the hostname. */
const char *ats_wireless_discovery_result_target(
    const ats_wireless_discovery_result_t *result);

typedef struct {
    bool master;
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_WIRELESS_DISCOVERY_NAME_CAPACITY];
    char hostname[ATS_PAIRING_DEVICE_ID_CAPACITY + 1]; /* mDNS host name */
    uint16_t port;
    bool pairable;
} ats_wireless_discovery_config_t;

bool ats_wireless_discovery_parse_txt(
    const ats_wireless_discovery_txt_t *items, size_t item_count,
    ats_wireless_discovery_announcement_t *announcement);

bool ats_wireless_discovery_configure(
    const ats_wireless_discovery_config_t *config);
void ats_wireless_discovery_set_network_available(bool available);
void ats_wireless_discovery_set_pairable(bool pairable);
size_t ats_wireless_discovery_get_results(
    ats_wireless_discovery_result_t *results, size_t capacity);

#ifdef __cplusplus
}
#endif
