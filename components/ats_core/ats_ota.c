#include "ats_ota.h"

#include <inttypes.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

/* Firmware reaches a device over USB, or for the gateway through its web
 * upload; there is no online update channel. What is left here is
 * shared by both: the running version and the post-boot rollback check. */

static const char *TAG = "ats_ota";

const char *ats_ota_running_version(void)
{
    const esp_app_desc_t *description = esp_app_get_description();
    return description != NULL ? description->version : "onbekend";
}

bool ats_ota_confirm_boot(bool healthy)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        ESP_LOGE(TAG, "draaiende OTA-partitie niet gevonden");
        return false;
    }

    esp_ota_img_states_t state;
    const esp_err_t state_result = esp_ota_get_state_partition(running, &state);
    ESP_LOGI(TAG, "boot slot=%s offset=0x%" PRIx32 " versie=%s state=%s",
             running->label, running->address, ats_ota_running_version(),
             state_result == ESP_OK ? "bekend" : "niet van toepassing");
    if (state_result != ESP_OK || state != ESP_OTA_IMG_PENDING_VERIFY) {
        return true;
    }

    if (!healthy) {
        ESP_LOGE(TAG, "nieuwe OTA-image faalde de bootcontrole; rollback");
        const esp_err_t rollback_result =
            esp_ota_mark_app_invalid_rollback_and_reboot();
        ESP_LOGE(TAG, "rollback kon niet worden gestart: %s",
                 esp_err_to_name(rollback_result));
        return false;
    }

    const esp_err_t confirm_result = esp_ota_mark_app_valid_cancel_rollback();
    if (confirm_result != ESP_OK) {
        ESP_LOGE(TAG, "OTA-boot bevestigen mislukt: %s",
                 esp_err_to_name(confirm_result));
        return false;
    }
    ESP_LOGI(TAG, "nieuwe OTA-image gezond; rollback geannuleerd");
    return true;
}
