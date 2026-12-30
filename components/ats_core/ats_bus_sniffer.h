#pragma once

#include <stdint.h>

/*
 * RS485 bus front end of the wired panel: UART setup, the receive task and
 * the RAS responder start.
 */

/* Puts the RS485 transceiver in receive before anything else runs. With
 * CONFIG_ATS_BUS_DE_GPIO >= 0 the enable pin is driven low (receive); without
 * it the automatic-direction TX pin is latched high (receive). Call it as the
 * very first thing in app_main. */
void ats_bus_sniffer_prepare_receive_idle(void);

/* Installs UART, sets pins per Kconfig and settings, starts RAS emulator
 * (unless monitor mode) and the bus task. Aborts on driver errors, as now. */
void ats_bus_sniffer_start(void);

/* Milliseconds since the last byte block came in from the bus, or -1 when
 * nothing has been received since boot. Safe from any task. */
int32_t ats_bus_sniffer_rx_age_ms(void);
