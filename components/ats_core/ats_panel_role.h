#pragma once

typedef enum {
    ATS_PANEL_ROLE_WIRED = 0,
    ATS_PANEL_ROLE_WIRELESS_SECONDARY = 1,
} ats_panel_role_t;

/**
 * Initialize NVS and load the boot role from the ats_mqtt namespace.
 * Missing, unreadable and unknown values safely select wired.
 */
ats_panel_role_t ats_panel_role_load(void);

/** Return the role selected at boot without accessing NVS. */
ats_panel_role_t ats_panel_role_get(void);
