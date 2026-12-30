/*
 * Bus capture API (see ats_bus_capture.h). All Basic auth:
 *   GET  /api/capture           status
 *   POST /api/capture           {"action":"start"|"stop"|"clear"} -> 204
 *   GET  /api/capture/download  application/octet-stream (ATSCAP01)
 * The download pauses recording while it runs; records that arrive then
 * are counted as dropped. tools/ats_capture_dump.py decodes the file.
 */
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_http_server.h"

#include "ats_bus_capture.h"
#include "gw_web.h"

static const char *TAG = "gw_capture";

#define CAPTURE_CHUNK 4096U

static esp_err_t capture_get_handler(httpd_req_t *req)
{
    if (!gw_web_authorize(req)) {
        return ESP_OK;
    }
    ats_bus_capture_status_t status;
    ats_bus_capture_get_status(&status);
    cJSON *json = cJSON_CreateObject();
    const bool built = json != NULL
        && cJSON_AddBoolToObject(json, "available", status.available) != NULL
        && cJSON_AddBoolToObject(json, "running", status.running) != NULL
        && cJSON_AddNumberToObject(json, "capacity", (double)status.capacity) != NULL
        && cJSON_AddNumberToObject(json, "used", (double)status.used) != NULL
        && cJSON_AddNumberToObject(json, "records", status.records) != NULL
        && cJSON_AddNumberToObject(json, "evicted", status.evicted) != NULL
        && cJSON_AddNumberToObject(json, "dropped", status.dropped) != NULL;
    if (!built) {
        cJSON_Delete(json);
        return gw_web_send_error(req, "500 Internal Server Error",
                                 "Onvoldoende geheugen");
    }
    return gw_web_send_json(req, "200 OK", json);
}

static esp_err_t capture_post_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    esp_err_t result = ESP_OK;
    cJSON *json = gw_web_read_json(req, &result);
    if (json == NULL) {
        return result;
    }
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(json, "action");
    const char *name = cJSON_IsString(action) ? action->valuestring : "";
    bool ok = true;
    if (strcmp(name, "start") == 0) {
        ok = ats_bus_capture_set_running(true);
    } else if (strcmp(name, "stop") == 0) {
        ats_bus_capture_set_running(false);
    } else if (strcmp(name, "clear") == 0) {
        ats_bus_capture_clear();
    } else {
        gw_web_delete_json(json);
        return gw_web_send_error(req, "400 Bad Request",
                                 "action moet start, stop of clear zijn");
    }
    gw_web_delete_json(json);
    if (!ok) {
        return gw_web_send_error(req, "503 Service Unavailable",
                                 "Geen geheugen voor de busopname");
    }
    return gw_web_send_empty(req, "204 No Content");
}

static esp_err_t capture_download_handler(httpd_req_t *req)
{
    if (!gw_web_authorize(req)) {
        return ESP_OK;
    }
    if (!ats_bus_capture_read_begin()) {
        return gw_web_send_error(req, "409 Conflict",
                                 "Geen opname beschikbaar");
    }
    uint8_t *buffer = malloc(CAPTURE_CHUNK);
    if (buffer == NULL) {
        ats_bus_capture_read_end();
        return gw_web_send_error(req, "503 Service Unavailable",
                                 "Onvoldoende geheugen");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"ats_bus_capture.bin\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t result = ESP_OK;
    size_t offset = 0;
    size_t n;
    while ((n = ats_bus_capture_read(offset, buffer, CAPTURE_CHUNK)) > 0) {
        result = httpd_resp_send_chunk(req, (const char *)buffer, n);
        if (result != ESP_OK) {
            break;
        }
        offset += n;
    }
    ats_bus_capture_read_end();
    free(buffer);
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "capture download aborted after %u bytes",
                 (unsigned)offset);
        return result;
    }
    ESP_LOGI(TAG, "capture downloaded (%u bytes)", (unsigned)offset);
    return httpd_resp_send_chunk(req, NULL, 0);
}

esp_err_t gw_capture_register(httpd_handle_t server)
{
    static const httpd_uri_t handlers[] = {
        {.uri = "/api/capture", .method = HTTP_GET,
         .handler = capture_get_handler},
        {.uri = "/api/capture", .method = HTTP_POST,
         .handler = capture_post_handler},
        {.uri = "/api/capture/download", .method = HTTP_GET,
         .handler = capture_download_handler},
    };
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i) {
        const esp_err_t result =
            httpd_register_uri_handler(server, &handlers[i]);
        if (result != ESP_OK) {
            return result;
        }
    }
    return ESP_OK;
}
