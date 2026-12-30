#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define GW_AUTH_PASSWORD_MIN 10
#define GW_AUTH_PASSWORD_MAX 64

/* Admin password record in NVS namespace "gw_auth": "salt" (16-byte blob),
 * "iter" (u32) and "hash" (32-byte blob, PBKDF2-HMAC-SHA256). Requires
 * nvs_flash_init(), which ats_mqtt_init() does. */

/* True once the full record is stored. Only reads NVS key "hash", which is
 * written last, so it is cheap and never true for a half-written record. */
bool gw_auth_store_has_password(void);

/* Store a new password (10..64 bytes, else ESP_ERR_INVALID_ARG). Takes a few
 * hundred milliseconds of CPU for the key derivation. */
esp_err_t gw_auth_store_set_password(const char *password);

/* Constant-time check against the stored hash. False when no password is
 * set or the record is unreadable. Same cost as set_password. */
bool gw_auth_store_verify(const char *password);
