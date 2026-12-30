#include "gw_api_util.h"

#include <stddef.h>
#include <string.h>

bool gw_api_valid_device_id(const char *id)
{
    if (id == NULL || id[0] == '\0') {
        return false;
    }
    size_t length = 0;
    for (const char *c = id; *c != '\0'; ++c) {
        if (++length > GW_API_DEVICE_ID_MAX) {
            return false;
        }
        /* ASCII ranges spelled out: isalnum() follows the locale. */
        const bool allowed = (*c >= 'a' && *c <= 'z')
                          || (*c >= 'A' && *c <= 'Z')
                          || (*c >= '0' && *c <= '9')
                          || *c == '_';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

bool gw_api_ip_in_subnet(uint32_t ip, uint32_t net_ip, uint32_t netmask)
{
    if (net_ip == 0 || netmask == 0) {
        return false;
    }
    return (ip & netmask) == (net_ip & netmask);
}

bool gw_api_request_header_ok(const char *value)
{
    return value != NULL && strcmp(value, GW_API_REQUEST_HEADER_VALUE) == 0;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

bool gw_api_content_type_is_json(const char *value)
{
    static const char media_type[] = "application/json";
    if (value == NULL) {
        return false;
    }
    while (is_space(*value)) {
        ++value;
    }
    for (size_t i = 0; i < sizeof(media_type) - 1U; ++i) {
        char c = value[i];
        /* ASCII folding spelled out: tolower() follows the locale. */
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != media_type[i]) {
            return false;
        }
    }
    value += sizeof(media_type) - 1U;
    while (is_space(*value)) {
        ++value;
    }
    return *value == '\0' || *value == ';';
}
