#include "gw_auth.h"

#include <string.h>

#include "test_util.h"

static void test_parse_basic_ok(void)
{
    char user[16], pass[16];
    EXPECT(gw_auth_parse_basic("Basic YWRtaW46Z2VoZWlt", user, sizeof(user),
                               pass, sizeof(pass)));
    EXPECT(strcmp(user, "admin") == 0);
    EXPECT(strcmp(pass, "geheim") == 0);
}

static void test_parse_basic_colon_in_password(void)
{
    char user[16], pass[16];
    EXPECT(gw_auth_parse_basic("Basic YWRtaW46YTpi", user, sizeof(user), pass,
                               sizeof(pass)));
    EXPECT(strcmp(user, "admin") == 0);
    EXPECT(strcmp(pass, "a:b") == 0);
}

static void test_parse_basic_rejects(void)
{
    char user[6], pass[16];
    EXPECT(!gw_auth_parse_basic("Bearer x", user, sizeof(user), pass,
                                sizeof(pass)));
    EXPECT(!gw_auth_parse_basic("Basic !!!", user, sizeof(user), pass,
                                sizeof(pass)));
    EXPECT(!gw_auth_parse_basic(NULL, user, sizeof(user), pass, sizeof(pass)));
    /* "administrator:geheim": user does not fit in 6 bytes. */
    EXPECT(!gw_auth_parse_basic("Basic YWRtaW5pc3RyYXRvcjpnZWhlaW0=", user,
                                sizeof(user), pass, sizeof(pass)));
    /* No colon: "admin". */
    EXPECT(!gw_auth_parse_basic("Basic YWRtaW4=", user, sizeof(user), pass,
                                sizeof(pass)));
    /* Password too long for its buffer. */
    char small[4];
    EXPECT(!gw_auth_parse_basic("Basic YWRtaW46Z2VoZWlt", user, sizeof(user),
                                small, sizeof(small)));
    EXPECT(small[0] == '\0');
}

static void test_parse_basic_rejects_nul_and_bad_char(void)
{
    char user[16], pass[16];
    /* "admin\0x:pw" */
    EXPECT(!gw_auth_parse_basic("Basic YWRtaW4AeDpwdw==", user, sizeof(user),
                                pass, sizeof(pass)));
    /* "admin:correct\0junk" */
    EXPECT(!gw_auth_parse_basic("Basic YWRtaW46Y29ycmVjdABqdW5r", user,
                                sizeof(user), pass, sizeof(pass)));
    /* Length is a multiple of 4 but '!' is not base64. */
    EXPECT(!gw_auth_parse_basic("Basic YW!u", user, sizeof(user), pass,
                                sizeof(pass)));
}

static void test_limiter(void)
{
    gw_auth_limiter_t limiter = {0};
    const uint64_t t = 1000;
    for (int i = 0; i < 4; i++) {
        gw_auth_limiter_record(&limiter, false, t);
        EXPECT(gw_auth_limiter_allowed(&limiter, t));
    }
    gw_auth_limiter_record(&limiter, false, t);
    EXPECT(!gw_auth_limiter_allowed(&limiter, t));
    EXPECT(!gw_auth_limiter_allowed(&limiter, t + 29999));
    EXPECT(gw_auth_limiter_allowed(&limiter, t + 30000));
}

static void test_limiter_success_resets(void)
{
    gw_auth_limiter_t limiter = {0};
    for (int i = 0; i < 4; i++) {
        gw_auth_limiter_record(&limiter, false, 5);
    }
    gw_auth_limiter_record(&limiter, true, 5);
    EXPECT(limiter.failures == 0);
    for (int i = 0; i < 4; i++) {
        gw_auth_limiter_record(&limiter, false, 5);
    }
    EXPECT(gw_auth_limiter_allowed(&limiter, 5));
}

int main(void)
{
    test_parse_basic_ok();
    test_parse_basic_colon_in_password();
    test_parse_basic_rejects();
    test_parse_basic_rejects_nul_and_bad_char();
    test_limiter();
    test_limiter_success_resets();
    return test_summary("test_gw_auth");
}
