#include <string.h>

#include "ats_wireless_discovery.h"
#include "test_util.h"

#define TXT(name, text) \
    {name, (const uint8_t *)(text), sizeof(text) - 1U}

static void valid_items(ats_wireless_discovery_txt_t items[7])
{
    const ats_wireless_discovery_txt_t values[] = {
        TXT("role", "wired"),
        TXT("protocol_major", "1"),
        TXT("protocol_minor", "0"),
        TXT("device_id", "ats_001122aabbcc"),
        TXT("name", "Paneel beneden"),
        TXT("pairable", "no"),
        TXT("multi_slave", "1"),
    };
    memcpy(items, values, sizeof(values));
}

static void test_valid_announcement(void)
{
    ats_wireless_discovery_txt_t items[7];
    valid_items(items);
    ats_wireless_discovery_announcement_t announcement;
    EXPECT(ats_wireless_discovery_parse_txt(
        items, 7U, &announcement));
    EXPECT(strcmp(announcement.device_id, "ats_001122aabbcc") == 0);
    EXPECT(strcmp(announcement.name, "Paneel beneden") == 0);
    EXPECT(announcement.protocol_major == 1U);
    EXPECT(announcement.protocol_minor == 0U);
    EXPECT(announcement.pairing_port
           == ATS_WIRELESS_DISCOVERY_DEFAULT_PAIRING_PORT);
    EXPECT(!announcement.pairable);
    EXPECT(announcement.multi_slave);
    EXPECT(announcement.compatible);
}

static void test_incompatible_is_visible_but_marked(void)
{
    ats_wireless_discovery_txt_t items[7];
    valid_items(items);
    static const uint8_t future[] = "2";
    items[1].value = future;
    items[1].value_length = sizeof(future) - 1U;
    ats_wireless_discovery_announcement_t announcement;
    EXPECT(ats_wireless_discovery_parse_txt(
        items, 7U, &announcement));
    EXPECT(!announcement.compatible);
    EXPECT(announcement.protocol_major == 2U);
}

static void test_malformed_or_incomplete_is_rejected(void)
{
    ats_wireless_discovery_txt_t items[8];
    valid_items(items);
    ats_wireless_discovery_announcement_t announcement;
    EXPECT(!ats_wireless_discovery_parse_txt(
        items, 6U, &announcement));

    valid_items(items);
    items[0] = (ats_wireless_discovery_txt_t)TXT("role", "wireless");
    EXPECT(!ats_wireless_discovery_parse_txt(
        items, 7U, &announcement));

    valid_items(items);
    items[3] = (ats_wireless_discovery_txt_t)TXT("device_id", "bad id");
    EXPECT(!ats_wireless_discovery_parse_txt(
        items, 7U, &announcement));

    valid_items(items);
    items[7] = items[4];
    EXPECT(!ats_wireless_discovery_parse_txt(
        items, 8U, &announcement));

    valid_items(items);
    items[1] = (ats_wireless_discovery_txt_t)TXT(
        "protocol_major", "65536");
    EXPECT(!ats_wireless_discovery_parse_txt(
        items, 7U, &announcement));
}

int main(void)
{
    test_valid_announcement();
    test_incompatible_is_visible_but_marked();
    test_malformed_or_incomplete_is_rejected();
    return test_summary("test_ats_wireless_discovery");
}
