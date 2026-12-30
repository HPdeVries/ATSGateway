#include "gw_auth_store.h"

#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "psa/crypto.h"

#define GW_AUTH_NAMESPACE "gw_auth"
#define GW_AUTH_HASH_KEY  "hash"
#define GW_AUTH_SALT_KEY  "salt"
#define GW_AUTH_ITER_KEY  "iter"

#define GW_AUTH_SALT_LEN   16
#define GW_AUTH_HASH_LEN   32
#define GW_AUTH_ITERATIONS 10000u

static const char *TAG = "gw_auth_store";

static void wipe(void *buffer, size_t length)
{
    volatile uint8_t *p = buffer;
    while (length-- > 0) {
        *p++ = 0;
    }
}

/* PBKDF2-HMAC-SHA256 through the PSA key derivation API (mbedTLS 4 has no
 * mbedtls_pkcs5_pbkdf2_hmac_ext). */
static bool derive(const char *password, const uint8_t salt[GW_AUTH_SALT_LEN],
                   uint32_t iterations, uint8_t hash[GW_AUTH_HASH_LEN])
{
    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_crypto_init failed");
        return false;
    }
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    bool ok = psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256)) ==
                  PSA_SUCCESS &&
              psa_key_derivation_input_integer(
                  &op, PSA_KEY_DERIVATION_INPUT_COST, iterations) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT,
                                             salt, GW_AUTH_SALT_LEN) ==
                  PSA_SUCCESS &&
              psa_key_derivation_input_bytes(
                  &op, PSA_KEY_DERIVATION_INPUT_PASSWORD,
                  (const uint8_t *)password, strlen(password)) == PSA_SUCCESS &&
              psa_key_derivation_output_bytes(&op, hash, GW_AUTH_HASH_LEN) ==
                  PSA_SUCCESS;
    psa_key_derivation_abort(&op);
    if (!ok) {
        ESP_LOGE(TAG, "key derivation failed");
        wipe(hash, GW_AUTH_HASH_LEN);
    }
    return ok;
}

bool gw_auth_store_has_password(void)
{
    nvs_handle_t handle;
    /* A namespace that was never written does not exist yet:
     * ESP_ERR_NVS_NOT_FOUND, so no password. */
    if (nvs_open(GW_AUTH_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    const bool found = nvs_find_key(handle, GW_AUTH_HASH_KEY, NULL) == ESP_OK;
    nvs_close(handle);
    return found;
}

esp_err_t gw_auth_store_set_password(const char *password)
{
    if (password == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t length = strlen(password);
    if (length < GW_AUTH_PASSWORD_MIN || length > GW_AUTH_PASSWORD_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t salt[GW_AUTH_SALT_LEN];
    uint8_t hash[GW_AUTH_HASH_LEN];
    esp_fill_random(salt, sizeof(salt));
    if (!derive(password, salt, GW_AUTH_ITERATIONS, hash)) {
        return ESP_FAIL;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(GW_AUTH_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        /* Salt and iterations first, hash last: for a first password,
         * has_password only turns true once the whole record is there.
         * Each nvs_set_* reaches flash on its own; nvs_commit does not make
         * the three writes atomic. When replacing a password, a power cut
         * can leave a new salt with the old hash, locking the admin out
         * until BOOT recovery, which is acceptable. */
        err = nvs_set_blob(handle, GW_AUTH_SALT_KEY, salt, sizeof(salt));
        if (err == ESP_OK) {
            err = nvs_set_u32(handle, GW_AUTH_ITER_KEY, GW_AUTH_ITERATIONS);
        }
        if (err == ESP_OK) {
            err = nvs_set_blob(handle, GW_AUTH_HASH_KEY, hash, sizeof(hash));
        }
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    wipe(hash, sizeof(hash));
    return err;
}

bool gw_auth_store_verify(const char *password)
{
    if (password == NULL) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(GW_AUTH_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint8_t salt[GW_AUTH_SALT_LEN];
    uint8_t stored[GW_AUTH_HASH_LEN];
    uint32_t iterations = 0;
    size_t salt_len = sizeof(salt);
    size_t stored_len = sizeof(stored);
    const bool loaded =
        nvs_get_blob(handle, GW_AUTH_SALT_KEY, salt, &salt_len) == ESP_OK &&
        salt_len == sizeof(salt) &&
        nvs_get_u32(handle, GW_AUTH_ITER_KEY, &iterations) == ESP_OK &&
        nvs_get_blob(handle, GW_AUTH_HASH_KEY, stored, &stored_len) == ESP_OK &&
        stored_len == sizeof(stored) &&
        /* Only the count we write is valid: a corrupt huge value would run
         * PBKDF2 for hours inside the HTTP handler and trip the task
         * watchdog, and the limiter only counts after verify returns. */
        iterations == GW_AUTH_ITERATIONS;
    nvs_close(handle);
    if (!loaded) {
        wipe(stored, sizeof(stored));
        return false;
    }

    uint8_t computed[GW_AUTH_HASH_LEN];
    bool match = false;
    if (derive(password, salt, iterations, computed)) {
        uint8_t diff = 0;
        for (size_t i = 0; i < sizeof(computed); i++) {
            diff |= (uint8_t)(computed[i] ^ stored[i]);
        }
        match = diff == 0;
    }
    wipe(computed, sizeof(computed));
    wipe(stored, sizeof(stored));
    return match;
}
