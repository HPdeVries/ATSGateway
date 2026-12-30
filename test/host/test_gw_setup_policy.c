#include "gw_setup_policy.h"

#include "test_util.h"

static void test_mode_at_boot(void)
{
    EXPECT(gw_setup_policy_at_boot(false, false) == GW_SETUP_FIRST_RUN);
    EXPECT(gw_setup_policy_at_boot(true, true) == GW_SETUP_RECOVERY);
    EXPECT(gw_setup_policy_at_boot(true, false) == GW_SETUP_OFF);
    EXPECT(gw_setup_policy_at_boot(false, true) == GW_SETUP_FIRST_RUN);
}

static void test_first_run_stops_with_password_and_station(void)
{
    EXPECT(gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, 100, true, true));
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, 100, true,
                                        false));
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, 100, false,
                                        true));
}

static void test_first_run_without_password_never_times_out(void)
{
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, 900, false,
                                        false));
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, UINT32_MAX,
                                        false, true));
}

static void test_first_run_with_password_times_out(void)
{
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, 899, true,
                                        false));
    EXPECT(gw_setup_policy_should_stop(GW_SETUP_FIRST_RUN, 900, true, false));
}

static void test_recovery_stops_after_fifteen_minutes(void)
{
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_RECOVERY, 899, false,
                                        false));
    EXPECT(gw_setup_policy_should_stop(GW_SETUP_RECOVERY, 900, false, false));
}

static void test_recovery_survives_password_and_station(void)
{
    EXPECT(!gw_setup_policy_should_stop(GW_SETUP_RECOVERY, 100, true, true));
    EXPECT(gw_setup_policy_should_stop(GW_SETUP_RECOVERY, 900, true, true));
}

static void test_boot_button_needs_five_seconds(void)
{
    EXPECT(!gw_setup_policy_boot_button(0));
    EXPECT(!gw_setup_policy_boot_button(4999));
    EXPECT(gw_setup_policy_boot_button(5000));
    EXPECT(gw_setup_policy_boot_button(UINT32_MAX));
}

static void test_off_stays_off(void)
{
    EXPECT(gw_setup_policy_should_stop(GW_SETUP_OFF, 0, false, false));
}

int main(void)
{
    test_mode_at_boot();
    test_first_run_stops_with_password_and_station();
    test_first_run_without_password_never_times_out();
    test_first_run_with_password_times_out();
    test_recovery_stops_after_fifteen_minutes();
    test_recovery_survives_password_and_station();
    test_boot_button_needs_five_seconds();
    test_off_stays_off();
    return test_summary("test_gw_setup_policy");
}
