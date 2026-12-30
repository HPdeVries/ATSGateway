/*
 * Switch the RS485 transceiver to receive as early as the second-stage
 * bootloader allows.
 *
 * On the Waveshare ESP32-S3-RS485-CAN, GPIO21 drives RS485_EN through the
 * pi163E31 isolator to DE and /RE of the SP3485EN together: high = transmit
 * (receiver off), low = receive. A 4.7k pull-up to the isolated 3V3 sits on
 * that enable line, so while GPIO21 is not driven the transmitter is ON and
 * the gateway holds the ATS bus. Left alone, that lasts until the app's
 * ats_bus_sniffer_prepare_receive_idle(), after the bootloader has loaded and
 * verified a multi-megabyte image from flash.
 *
 * The ROM boot phase before this hook cannot be shortened: the pin floats
 * from reset until the ROM hands over to the bootloader, and no firmware
 * runs in that window. This hook is the first code that does.
 *
 * Only register writes and ROM functions are used: bootloader_before_init()
 * runs before BSS, flash and the console are set up.
 *
 * The app takes the pin over without a glitch: GPIO state survives the jump
 * from bootloader to app (nothing resets the pad), and the app's
 * prepare_rs485_enable_receive() writes the output latch low before it
 * reconfigures the pin, so the level stays low throughout.
 */
#include <stdint.h>

#include "esp_rom_gpio.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_sig_map.h"
#include "soc/io_mux_reg.h"

/* Hardcoded rather than CONFIG_ATS_BUS_DE_GPIO: the bootloader subproject
 * generates its sdkconfig.h from the Kconfig of its own components only, so
 * the ats_core symbols are not defined here. gw_main.c has a static assert
 * that the app's CONFIG_ATS_BUS_DE_GPIO is this same pin. */
#define GW_RS485_ENABLE_GPIO 21

/* Referenced by the bootloader link so that this library, whose hooks are
 * otherwise only weak overrides, is included. */
void bootloader_hooks_include(void)
{
}

void bootloader_before_init(void)
{
    /* Latch low before the output is enabled, so the pin goes straight from
     * floating (transmit, via the pull-up) to driven low (receive). */
    gpio_ll_set_level(&GPIO, GW_RS485_ENABLE_GPIO, 0);
    gpio_ll_pulldown_en(&GPIO, GW_RS485_ENABLE_GPIO);
    gpio_ll_pullup_dis(&GPIO, GW_RS485_ENABLE_GPIO);
    gpio_ll_od_disable(&GPIO, GW_RS485_ENABLE_GPIO);
    esp_rom_gpio_connect_out_signal(GW_RS485_ENABLE_GPIO, SIG_GPIO_OUT_IDX,
                                    false, false);
    esp_rom_gpio_pad_select_gpio(GW_RS485_ENABLE_GPIO);
    gpio_ll_output_enable(&GPIO, GW_RS485_ENABLE_GPIO);
}
