#include "gw_setup_policy.h"

gw_setup_mode_t gw_setup_policy_at_boot(bool admin_password_set,
                                        bool boot_button_held_5s)
{
    if (!admin_password_set) {
        return GW_SETUP_FIRST_RUN;
    }
    return boot_button_held_5s ? GW_SETUP_RECOVERY : GW_SETUP_OFF;
}

bool gw_setup_policy_should_stop(gw_setup_mode_t mode, uint32_t elapsed_s,
                                 bool admin_password_set, bool sta_connected)
{
    const bool timed_out = elapsed_s >= GW_SETUP_TIMEOUT_S;
    switch (mode) {
    case GW_SETUP_FIRST_RUN:
        return admin_password_set && (sta_connected || timed_out);
    case GW_SETUP_RECOVERY:
        return timed_out;
    case GW_SETUP_OFF:
    default:
        return true;
    }
}

bool gw_setup_policy_boot_button(uint32_t held_ms)
{
    return held_ms >= GW_SETUP_BUTTON_HOLD_MS;
}
