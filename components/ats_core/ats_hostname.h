#pragma once

/* Network hostname (DHCP option 12 and mDNS). An empty setting means the
 * automatic name derived from the device id ("ats_a1b2c3d4e5f6" ->
 * "ats-a1b2c3d4e5f6"). Pure C for host tests. */

#include <stdbool.h>
#include <stddef.h>

#define ATS_HOSTNAME_MAX 32U

/* Empty, or 1..ATS_HOSTNAME_MAX of a-z, 0-9 and '-', not starting or
 * ending with '-' (RFC 1123 label). Uppercase is not accepted: store the
 * lowercase form. */
bool ats_hostname_valid(const char *hostname);

/* The hostname in use: `configured` when non-empty, else device_id with
 * '_' and '.' turned into '-'. */
void ats_hostname_effective(const char *configured, const char *device_id,
                            char *out, size_t capacity);
