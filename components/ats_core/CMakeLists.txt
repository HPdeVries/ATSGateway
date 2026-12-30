idf_component_register(SRCS "ats_bus_sniffer.c" "ats_bus_capture.c" "ats_bus_capture_ring.c" "ats_hostname.c" "ats_keypad_text.c" "ats_area_sequence.c" "ats_ras_emulator.c" "ats_mqtt.c"
                            "ats_panel_role.c"
                            "ats_panel_state.c" "ats_ui_hooks.c"
                            "ats_panel_engine.c"
                            "ats_wireless_protocol.c"
                            "ats_pairing.c"
                            "ats_wireless_master.c"
                            "ats_wireless_slave.c"
                            "ats_wireless_discovery.c"
                            "ats_wireless_pairing.c"
                            "ats_wireless_pairing_esp.c"
                            "ats_wireless_link.c"
                            "ats_input_arbiter.c"
                            "ats_lcd_emulator.c"
                            "ats_wireless_config.c"
                            "ats_ota.c" "ats_home_info.c"
                            "ats_protocol.c" "ats_state.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_gpio esp_driver_uart esp_timer
                                esp_event esp_netif esp_wifi mqtt nvs_flash
                                esp_app_format app_update mbedtls
                                esp-tls lwip mdns)
