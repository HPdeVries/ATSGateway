#pragma once

#include "gw_setup_policy.h"

/*
 * Setup access point "ATS-Gateway-XXXX" (open, captive portal on http://192.168.4.1). It
 * starts at boot on first run (no admin password yet), and in recovery
 * mode whenever BOOT (GPIO0, active low) is held for 5 s continuously
 * while the gateway runs. Not during a reset: GPIO0 is the boot-mode
 * strapping pin, and low at reset starts the chip in ROM download mode.
 * gw_setup_policy decides when the AP stops. Call once from app_main after
 * ats_mqtt_init() succeeded; it never blocks.
 */
void gw_setup_start_if_needed(void);

/* Called once, from the setup task, when the setup access point stops.
 * Set it before gw_setup_start_if_needed(). */
void gw_setup_on_finished(void (*callback)(void));

/* The current setup mode; GW_SETUP_OFF while the AP is off. Safe from any
 * task. */
gw_setup_mode_t gw_setup_mode(void);
