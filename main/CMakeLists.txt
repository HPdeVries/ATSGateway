idf_component_register(SRCS "gw_main.c"
                            "gw_api.c"
                            "gw_api_util.c"
                            "gw_auth.c"
                            "gw_auth_store.c"
                            "gw_dns.c"
                            "gw_portal.c"
                            "gw_firmware.c"
                            "gw_capture.c"
                            "gw_firmware_image.c"
                            "gw_setup.c"
                            "gw_setup_policy.c"
                            "gw_web.c"
                       INCLUDE_DIRS "."
                       REQUIRES ats_core cjson esp_http_server esp_https_server esp_netif
                                esp_system esp_driver_gpio esp_timer lwip
                                mbedtls nvs_flash app_update
                       EMBED_TXTFILES "www/index.html" "www/portal.html")
