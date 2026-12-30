#include "gw_api_util.h"

#include <string.h>

#include "test_util.h"

static void test_device_id_accepts(void)
{
    EXPECT(gw_api_valid_device_id("ats_a1b2c3"));
    EXPECT(gw_api_valid_device_id("A"));
    EXPECT(gw_api_valid_device_id("Panel_09"));

    char longest[GW_API_DEVICE_ID_MAX + 1];
    memset(longest, 'x', GW_API_DEVICE_ID_MAX);
    longest[GW_API_DEVICE_ID_MAX] = '\0';
    EXPECT(gw_api_valid_device_id(longest));
}

static void test_device_id_rejects(void)
{
    EXPECT(!gw_api_valid_device_id(NULL));
    EXPECT(!gw_api_valid_device_id(""));
    EXPECT(!gw_api_valid_device_id("ats-a1b2"));
    EXPECT(!gw_api_valid_device_id("ats a1b2"));
    EXPECT(!gw_api_valid_device_id("../nvs"));
    EXPECT(!gw_api_valid_device_id("ats%00"));
    EXPECT(!gw_api_valid_device_id("ats/x"));
    EXPECT(!gw_api_valid_device_id("\xc3\xa9"));

    char too_long[GW_API_DEVICE_ID_MAX + 2];
    memset(too_long, 'x', GW_API_DEVICE_ID_MAX + 1);
    too_long[GW_API_DEVICE_ID_MAX + 1] = '\0';
    EXPECT(!gw_api_valid_device_id(too_long));
}

/* Host-order helper: a.b.c.d as one number. */
static uint32_t ip4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    return (a << 24) | (b << 16) | (c << 8) | d;
}

static void test_ip_in_subnet(void)
{
    const uint32_t ap = ip4(192, 168, 4, 1);
    const uint32_t mask = ip4(255, 255, 255, 0);
    EXPECT(gw_api_ip_in_subnet(ip4(192, 168, 4, 2), ap, mask));
    EXPECT(gw_api_ip_in_subnet(ip4(192, 168, 4, 254), ap, mask));
    EXPECT(gw_api_ip_in_subnet(ap, ap, mask));
    EXPECT(!gw_api_ip_in_subnet(ip4(192, 168, 1, 20), ap, mask));
    EXPECT(!gw_api_ip_in_subnet(ip4(10, 0, 0, 1), ap, mask));
    EXPECT(!gw_api_ip_in_subnet(ip4(192, 168, 5, 2), ap, mask));
}

static void test_ip_in_subnet_unconfigured(void)
{
    /* An AP netif without an address must not match every client. */
    EXPECT(!gw_api_ip_in_subnet(ip4(192, 168, 1, 20), 0, 0));
    EXPECT(!gw_api_ip_in_subnet(ip4(192, 168, 1, 20), ip4(192, 168, 4, 1),
                                0));
    EXPECT(!gw_api_ip_in_subnet(0, 0, ip4(255, 255, 255, 0)));
}

static void test_request_header(void)
{
    EXPECT(gw_api_request_header_ok("1"));
    EXPECT(!gw_api_request_header_ok(NULL));
    EXPECT(!gw_api_request_header_ok(""));
    EXPECT(!gw_api_request_header_ok("0"));
    EXPECT(!gw_api_request_header_ok("11"));
    EXPECT(!gw_api_request_header_ok("1 "));
    EXPECT(!gw_api_request_header_ok("true"));
}

static void test_content_type_json(void)
{
    EXPECT(gw_api_content_type_is_json("application/json"));
    EXPECT(gw_api_content_type_is_json("Application/JSON"));
    EXPECT(gw_api_content_type_is_json("application/json; charset=utf-8"));
    EXPECT(gw_api_content_type_is_json("application/json;charset=UTF-8"));
    EXPECT(gw_api_content_type_is_json(" application/json "));
    EXPECT(gw_api_content_type_is_json("application/json\t;x=y"));

    EXPECT(!gw_api_content_type_is_json(NULL));
    EXPECT(!gw_api_content_type_is_json(""));
    EXPECT(!gw_api_content_type_is_json("text/plain"));
    EXPECT(!gw_api_content_type_is_json("text/plain; charset=utf-8"));
    EXPECT(!gw_api_content_type_is_json("application/x-www-form-urlencoded"));
    EXPECT(!gw_api_content_type_is_json("multipart/form-data; boundary=x"));
    EXPECT(!gw_api_content_type_is_json("application/jsonx"));
    EXPECT(!gw_api_content_type_is_json("application/json-seq"));
    EXPECT(!gw_api_content_type_is_json("application/json x"));
    EXPECT(!gw_api_content_type_is_json("text/application/json"));
}

int main(void)
{
    test_device_id_accepts();
    test_device_id_rejects();
    test_ip_in_subnet();
    test_ip_in_subnet_unconfigured();
    test_request_header();
    test_content_type_json();
    return test_summary("gw_api_util");
}
