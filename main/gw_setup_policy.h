#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * When the setup access point runs. Pure logic, no ESP-IDF, so the host
 * tests in test/host can pin it down.
 */

/* Fifteen minutes. */
#define GW_SETUP_TIMEOUT_S 900U
/* How long BOOT must be held, continuously, to ask for recovery. */
#define GW_SETUP_BUTTON_HOLD_MS 5000U

typedef enum {
    GW_SETUP_OFF,
    /* No admin password yet: the AP is the only way in. */
    GW_SETUP_FIRST_RUN,
    /* BOOT held 5 s while running: physical access may reset the password. */
    GW_SETUP_RECOVERY,
} gw_setup_mode_t;

/* The mode to start in, or (with boot_button_held_5s true) the mode a 5 s
 * BOOT hold asks for while running. A missing password wins over the
 * button: without one there is nothing to recover, and first run already
 * keeps the AP on. */
gw_setup_mode_t gw_setup_policy_at_boot(bool admin_password_set,
                                        bool boot_button_held_5s);

/* True once BOOT has been held continuously for held_ms milliseconds long
 * enough to ask for recovery. BOOT is GPIO0, the boot-mode strapping pin:
 * held during a reset it selects ROM download mode, so it only counts while
 * the app runs. */
bool gw_setup_policy_boot_button(uint32_t held_ms);

/*
 * Whether a running setup AP should be switched off now, elapsed_s seconds
 * after it started.
 * - First run: once there is both a password and a station connection, the
 *   web UI is reachable on the LAN and the AP is no longer needed. After
 *   15 minutes it also stops, but only once a password exists; without one
 *   the AP stays, or the gateway would lock itself out.
 * - Recovery: only the 15-minute timeout. The password is already set and
 *   the station is usually connected, so the first-run rule would close the
 *   recovery AP before anyone could use it.
 */
bool gw_setup_policy_should_stop(gw_setup_mode_t mode, uint32_t elapsed_s,
                                 bool admin_password_set, bool sta_connected);
