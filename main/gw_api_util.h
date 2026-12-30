#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Request-independent checks for the web API. Pure logic, no ESP-IDF, so
 * the host tests in test/host can pin them down.
 */

/* Longest device id accepted in /api/panels/{id}: one less than
 * ATS_PAIRING_DEVICE_ID_CAPACITY (32), which includes the NUL. */
#define GW_API_DEVICE_ID_MAX 31U

/* True for 1..GW_API_DEVICE_ID_MAX characters, each [A-Za-z0-9_]. */
bool gw_api_valid_device_id(const char *id);

/* True when ip lies in the subnet net_ip/netmask. All three in the same
 * byte order (lwIP keeps them in network order; any order works as long as
 * it is the same). A zero netmask or a zero net_ip never matches: that is
 * an interface without an address, not "everything". */
bool gw_api_ip_in_subnet(uint32_t ip, uint32_t net_ip, uint32_t netmask);

/* CSRF guard for state-changing requests. A browser sends a custom header
 * cross-site only after a CORS preflight, which this server never answers,
 * so an HTML form or a no-cors fetch from another site cannot carry it. */
#define GW_API_REQUEST_HEADER       "X-ATS-Request"
#define GW_API_REQUEST_HEADER_VALUE "1"

/* True when the X-ATS-Request header value (NULL when absent) is exactly
 * GW_API_REQUEST_HEADER_VALUE. */
bool gw_api_request_header_ok(const char *value);

/* True when a Content-Type header value (NULL when absent) names
 * application/json, case-insensitively, optionally followed by parameters
 * ("; charset=utf-8") and surrounding spaces or tabs. text/plain, the
 * form encodings and application/json-seq all fail. */
bool gw_api_content_type_is_json(const char *value);
