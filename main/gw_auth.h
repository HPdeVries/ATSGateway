#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Parse an HTTP "Authorization: Basic <base64>" header value into user and
 * password. Only the first ':' separates them, so a password may contain
 * colons. Returns false for a missing or non-Basic header, bad base64 or
 * output that does not fit (both buffers are NUL terminated on success and
 * left empty on failure). */
bool gw_auth_parse_basic(const char *header, char *user, size_t user_capacity,
                         char *password, size_t password_capacity);

/* Brute-force guard: GW_AUTH_MAX_FAILURES failures in a row lock logins
 * for GW_AUTH_LOCKOUT_MS. Zero-initialise before use. */
#define GW_AUTH_MAX_FAILURES 5
#define GW_AUTH_LOCKOUT_MS   30000u

typedef struct {
    uint8_t failures;
    uint64_t locked_until_ms;
} gw_auth_limiter_t;

bool gw_auth_limiter_allowed(const gw_auth_limiter_t *limiter, uint64_t now_ms);
void gw_auth_limiter_record(gw_auth_limiter_t *limiter, bool success,
                            uint64_t now_ms);
