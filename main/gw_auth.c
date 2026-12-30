#include "gw_auth.h"

#include <string.h>

static int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Decode standard base64 (with padding) into out. Returns the decoded
 * length, or -1 on bad input or when out is too small. Writes a NUL after
 * the data, so out_capacity must be at least length + 1. */
static int base64_decode(const char *in, uint8_t *out, size_t out_capacity)
{
    const size_t in_len = strlen(in);
    if (in_len == 0 || in_len % 4 != 0) {
        return -1;
    }
    size_t out_len = 0;
    for (size_t i = 0; i < in_len; i += 4) {
        int v[4];
        int pad = 0;
        for (int j = 0; j < 4; j++) {
            const char c = in[i + j];
            if (c == '=') {
                /* Padding only in the last quantum, last two places. */
                if (i + 4 != in_len || j < 2) {
                    return -1;
                }
                v[j] = 0;
                pad++;
            } else {
                if (pad > 0) {
                    return -1;
                }
                v[j] = base64_value(c);
                if (v[j] < 0) {
                    return -1;
                }
            }
        }
        const uint32_t block = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) |
                               ((uint32_t)v[2] << 6) | (uint32_t)v[3];
        const size_t produced = 3 - (size_t)pad;
        if (out_len + produced + 1 > out_capacity) {
            return -1;
        }
        out[out_len++] = (uint8_t)(block >> 16);
        if (produced > 1) out[out_len++] = (uint8_t)(block >> 8);
        if (produced > 2) out[out_len++] = (uint8_t)block;
    }
    out[out_len] = 0;
    return (int)out_len;
}

bool gw_auth_parse_basic(const char *header, char *user, size_t user_capacity,
                         char *password, size_t password_capacity)
{
    if (user == NULL || password == NULL || user_capacity == 0 ||
        password_capacity == 0) {
        return false;
    }
    user[0] = '\0';
    password[0] = '\0';
    if (header == NULL || strncmp(header, "Basic ", 6) != 0) {
        return false;
    }

    /* user:password; the longest accepted credentials decide the size. */
    uint8_t decoded[256];
    const int length = base64_decode(header + 6, decoded, sizeof(decoded));
    bool ok = false;
    /* An embedded NUL would truncate the C strings below, so a password
     * like "correct\0junk" would verify as "correct". Reject it. */
    if (length > 0 && memchr(decoded, '\0', (size_t)length) == NULL) {
        const char *colon = memchr(decoded, ':', (size_t)length);
        if (colon != NULL) {
            const size_t user_len = (size_t)(colon - (const char *)decoded);
            const size_t password_len = (size_t)length - user_len - 1;
            if (user_len < user_capacity && password_len < password_capacity) {
                memcpy(user, decoded, user_len);
                user[user_len] = '\0';
                memcpy(password, colon + 1, password_len);
                password[password_len] = '\0';
                ok = true;
            }
        }
    }
    /* The buffer held a password: wipe it through a volatile pointer. */
    volatile uint8_t *wipe = decoded;
    for (size_t i = 0; i < sizeof(decoded); i++) {
        wipe[i] = 0;
    }
    return ok;
}

bool gw_auth_limiter_allowed(const gw_auth_limiter_t *limiter, uint64_t now_ms)
{
    return now_ms >= limiter->locked_until_ms;
}

void gw_auth_limiter_record(gw_auth_limiter_t *limiter, bool success,
                            uint64_t now_ms)
{
    if (success) {
        limiter->failures = 0;
        limiter->locked_until_ms = 0;
        return;
    }
    if (limiter->failures < UINT8_MAX) {
        limiter->failures++;
    }
    if (limiter->failures >= GW_AUTH_MAX_FAILURES) {
        limiter->locked_until_ms = now_ms + GW_AUTH_LOCKOUT_MS;
        /* A fresh window of attempts after the lockout. */
        limiter->failures = 0;
    }
}
