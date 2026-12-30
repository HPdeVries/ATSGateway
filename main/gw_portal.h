#pragma once

#include "esp_err.h"

/*
 * Captive portal for the setup access point, over plain HTTP.
 *
 * While a setup mode is active (gw_setup_mode() != GW_SETUP_OFF):
 * - a DNS server on UDP port 53 answers every name with the AP's own
 *   address, for clients on the AP subnet only;
 * - an HTTP server on port 80 serves a small setup page (admin password and
 *   wifi) to clients that came in over the AP. Any other host name, such as
 *   a phone's connectivity check, is redirected to http://<AP address>/, so
 *   the phone opens the page by itself.
 * Outside setup, or for clients on the LAN, port 80 only redirects to the
 * HTTPS interface and DNS stays silent.
 *
 * The setup page sets the admin password without a login when one is
 * needed (first run without a password, or recovery), the same rule as
 * POST /api/password over the setup network. On a first run that already
 * has a password, it asks for that password before it changes wifi.
 *
 * Call once from app_main after gw_setup_start_if_needed().
 */
esp_err_t gw_portal_start(void);
