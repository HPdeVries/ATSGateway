#include <string.h>

#include "ats_hostname.h"
#include "test_util.h"

int main(void)
{
    EXPECT(ats_hostname_valid(""));
    EXPECT(ats_hostname_valid("ats-gateway"));
    EXPECT(ats_hostname_valid("a"));
    EXPECT(ats_hostname_valid("alarm2"));
    EXPECT(ats_hostname_valid("abcdefghijklmnopqrstuvwxyz012345"));   /* 32 */
    EXPECT(!ats_hostname_valid("abcdefghijklmnopqrstuvwxyz0123456")); /* 33 */
    EXPECT(!ats_hostname_valid("-ats"));
    EXPECT(!ats_hostname_valid("ats-"));
    EXPECT(!ats_hostname_valid("ATS"));
    EXPECT(!ats_hostname_valid("ats_gw"));
    EXPECT(!ats_hostname_valid("ats.local"));
    EXPECT(!ats_hostname_valid("ats gw"));
    EXPECT(!ats_hostname_valid(NULL));

    char out[40];
    ats_hostname_effective("", "ats_a1b2c3d4e5f6", out, sizeof(out));
    EXPECT(strcmp(out, "ats-a1b2c3d4e5f6") == 0);
    ats_hostname_effective(NULL, "a.b_c", out, sizeof(out));
    EXPECT(strcmp(out, "a-b-c") == 0);
    ats_hostname_effective("alarm", "ats_a1b2c3d4e5f6", out, sizeof(out));
    EXPECT(strcmp(out, "alarm") == 0);
    char small[4];
    ats_hostname_effective("", "ats_1234", small, sizeof(small));
    EXPECT(strcmp(small, "ats") == 0);
    return test_summary("test_ats_hostname");
}
