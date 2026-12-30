#include "ats_hostname.h"

#include <stdio.h>
#include <string.h>

bool ats_hostname_valid(const char *hostname)
{
    if (hostname == NULL) {
        return false;
    }
    const size_t length = strlen(hostname);
    if (length == 0U) {
        return true;
    }
    if (length > ATS_HOSTNAME_MAX || hostname[0] == '-'
            || hostname[length - 1U] == '-') {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const char c = hostname[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

void ats_hostname_effective(const char *configured, const char *device_id,
                            char *out, size_t capacity)
{
    if (out == NULL || capacity == 0U) {
        return;
    }
    const char *source = configured != NULL && configured[0] != '\0'
                       ? configured : (device_id != NULL ? device_id : "");
    snprintf(out, capacity, "%s", source);
    for (size_t i = 0; out[i] != '\0'; ++i) {
        if (out[i] == '_' || out[i] == '.') {
            out[i] = '-';
        }
    }
}
