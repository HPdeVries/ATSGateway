# The bootloader's hooks are weak symbols, so the linker would drop this
# library unless something references it: gw_boot_rs485.c defines
# bootloader_hooks_include(), which the bootloader link asks for.
idf_component_register(SRCS "gw_boot_rs485.c"
                       PRIV_REQUIRES esp_rom esp_hal_gpio soc)
