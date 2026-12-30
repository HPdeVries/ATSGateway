/*
 * POST /api/firmware: install a signed gateway app image uploaded from the
 * web interface (manual OTA; online updates stay off).
 *
 * Request: Basic auth, X-ATS-Request: 1, Content-Type
 * application/octet-stream, Content-Length = image size. The image goes
 * into the inactive OTA slot. Before any flash is written the image must
 * name the project "ats_gateway", so a panel image is refused.
 * esp_ota_end() checks the image and, with CONFIG_SECURE_SIGNED_ON_UPDATE,
 * its signature; only then is the slot selected and the gateway restarted.
 * A new image that does not boot healthy rolls back (ats_ota_confirm_boot).
 *
 * Runs on the single httpd task, so only one upload at a time.
 */
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_server.h"

#include "gw_api_util.h"
#include "gw_firmware_image.h"
#include "gw_web.h"

static const char *TAG = "gw_firmware";

#define FIRMWARE_CHUNK        4096U
#define FIRMWARE_RECV_RETRIES 5
#define FIRMWARE_TYPE_MAX     48U
#define FIRMWARE_VERSION_MAX  33U

static bool header_ok(httpd_req_t *req)
{
    char marker[4] = "";
    if (httpd_req_get_hdr_value_str(req, GW_API_REQUEST_HEADER, marker,
                                    sizeof(marker)) != ESP_OK
        || !gw_api_request_header_ok(marker)) {
        (void)gw_web_send_error(req, "403 Forbidden",
                                "Aanvraag geweigerd: kopregel "
                                GW_API_REQUEST_HEADER " ontbreekt");
        return false;
    }
    char type[FIRMWARE_TYPE_MAX] = "";
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type,
                                    sizeof(type)) != ESP_OK
        || strcmp(type, "application/octet-stream") != 0) {
        (void)gw_web_send_error(req, "415 Unsupported Media Type",
                                "Stuur de firmware als "
                                "application/octet-stream");
        return false;
    }
    return true;
}

/* Fill buffer with exactly `wanted` bytes; false on a closed or stalled
 * connection. */
static bool receive(httpd_req_t *req, uint8_t *buffer, size_t wanted)
{
    size_t have = 0;
    int retries = 0;
    while (have < wanted) {
        const int got = httpd_req_recv(req, (char *)buffer + have,
                                       wanted - have);
        if (got == HTTPD_SOCK_ERR_TIMEOUT && ++retries <= FIRMWARE_RECV_RETRIES) {
            continue;
        }
        if (got <= 0) {
            return false;
        }
        retries = 0;
        have += (size_t)got;
    }
    return true;
}

static esp_err_t fail(httpd_req_t *req, esp_ota_handle_t handle,
                      const char *status, const char *message)
{
    if (handle != 0) {
        (void)esp_ota_abort(handle);
    }
    ESP_LOGW(TAG, "firmware upload refused: %s", message);
    return gw_web_send_error(req, status, message);
}

esp_err_t gw_firmware_upload_handler(httpd_req_t *req)
{
    if (!header_ok(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (slot == NULL) {
        return fail(req, 0, "500 Internal Server Error",
                    "Geen vrije firmwarepartitie");
    }
    const size_t total = req->content_len;
    if (total < GW_FIRMWARE_IMAGE_PREFIX || total > slot->size) {
        return fail(req, 0, "413 Content Too Large",
                    "Bestandsgrootte past niet bij een firmware-image");
    }

    uint8_t *buffer = malloc(FIRMWARE_CHUNK);
    if (buffer == NULL) {
        return fail(req, 0, "503 Service Unavailable",
                    "Onvoldoende geheugen voor de upload");
    }
    esp_err_t result = ESP_OK;
    esp_ota_handle_t handle = 0;
    char version[FIRMWARE_VERSION_MAX] = "";

    size_t done = 0;
    size_t chunk = total < FIRMWARE_CHUNK ? total : FIRMWARE_CHUNK;
    if (!receive(req, buffer, chunk)) {
        result = fail(req, 0, "400 Bad Request", "Upload afgebroken");
        goto out;
    }
    if (!gw_firmware_image_check(buffer, chunk,
                                 esp_app_get_description()->project_name,
                                 version, sizeof(version))) {
        result = fail(req, 0, "422 Unprocessable Content",
                      "Dit is geen firmware voor de gateway");
        goto out;
    }
    ESP_LOGW(TAG, "firmware upload %s (%u bytes) into %s", version,
             (unsigned)total, slot->label);
    if (esp_ota_begin(slot, total, &handle) != ESP_OK) {
        handle = 0;
        result = fail(req, 0, "500 Internal Server Error",
                      "Firmwarepartitie kon niet worden gewist");
        goto out;
    }
    for (;;) {
        if (esp_ota_write(handle, buffer, chunk) != ESP_OK) {
            result = fail(req, handle, "500 Internal Server Error",
                          "Schrijven naar flash mislukt");
            goto out;
        }
        done += chunk;
        if (done >= total) {
            break;
        }
        chunk = total - done < FIRMWARE_CHUNK ? total - done : FIRMWARE_CHUNK;
        if (!receive(req, buffer, chunk)) {
            result = fail(req, handle, "400 Bad Request", "Upload afgebroken");
            goto out;
        }
    }
    /* Validates the image and, on secure builds, its signature. */
    const esp_err_t end_result = esp_ota_end(handle);
    handle = 0;
    if (end_result != ESP_OK) {
        result = fail(req, 0, "422 Unprocessable Content",
                      end_result == ESP_ERR_OTA_VALIDATE_FAILED
                          ? "Firmware ongeldig of niet ondertekend"
                          : "Firmware kon niet worden afgerond");
        goto out;
    }
    if (esp_ota_set_boot_partition(slot) != ESP_OK
        || gw_api_schedule_restart() != ESP_OK) {
        result = fail(req, 0, "500 Internal Server Error",
                      "Nieuwe firmware kon niet worden geactiveerd");
        goto out;
    }
    ESP_LOGW(TAG, "firmware %s installed; restarting", version);
    cJSON *body = cJSON_CreateObject();
    if (body == NULL || cJSON_AddStringToObject(body, "version", version) == NULL) {
        cJSON_Delete(body);
        result = gw_web_send_empty(req, "202 Accepted");
    } else {
        result = gw_web_send_json(req, "202 Accepted", body);
    }
out:
    free(buffer);
    return result;
}
