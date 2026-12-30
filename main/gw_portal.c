#include "gw_portal.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "ats_mqtt.h"
#include "gw_api_util.h"
#include "gw_auth.h"
#include "gw_auth_store.h"
#include "gw_dns.h"
#include "gw_setup.h"
#include "gw_web.h"

#define PORTAL_HTTP_PORT        80
/* esp_https_server uses 32768 for its control socket. */
#define PORTAL_CTRL_PORT        32770
#define PORTAL_STACK_SIZE       8192
#define PORTAL_MAX_SOCKETS      3
#define PORTAL_HOST_MAX         64
#define PORTAL_IP_TEXT_MAX      16
#define DNS_PORT                53
#define DNS_TASK_STACK          3072
#define DNS_TASK_PRIORITY       4

static const char *TAG = "gw_portal";

extern const char portal_html_start[] asm("_binary_portal_html_start");
extern const char portal_html_end[] asm("_binary_portal_html_end");

static httpd_handle_t s_server;
/* Wrong current passwords on the setup page. Only the portal's own httpd
 * task touches it. */
static gw_auth_limiter_t s_limiter;

static bool ap_info(esp_netif_ip_info_t *info)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    return ap != NULL && esp_netif_get_ip_info(ap, info) == ESP_OK
        && info->ip.addr != 0;
}

static bool ap_ip_text(char *text, size_t capacity)
{
    esp_netif_ip_info_t info;
    return ap_info(&info)
        && esp_ip4addr_ntoa(&info.ip, text, (int)capacity) != NULL;
}

static bool portal_active(httpd_req_t *req)
{
    return gw_setup_mode() != GW_SETUP_OFF && gw_web_from_setup_network(req);
}

/* The Host header without a port. Only plain host names and IPv4
 * addresses pass, so the value is safe to put in a Location header. */
static bool read_host(httpd_req_t *req, char *host, size_t capacity)
{
    host[0] = '\0';
    const size_t length = httpd_req_get_hdr_value_len(req, "Host");
    if (length == 0 || length >= capacity
            || httpd_req_get_hdr_value_str(req, "Host", host, capacity)
                   != ESP_OK) {
        host[0] = '\0';
        return false;
    }
    char *colon = strchr(host, ':');
    if (colon != NULL) {
        *colon = '\0';
    }
    if (host[0] == '\0') {
        return false;
    }
    for (const char *c = host; *c != '\0'; c++) {
        const bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z')
            || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-';
        if (!ok) {
            host[0] = '\0';
            return false;
        }
    }
    return true;
}

static esp_err_t redirect(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static const char *wifi_status_text(ats_wifi_status_t status)
{
    switch (status) {
    case ATS_WIFI_NOT_CONFIGURED: return "not_configured";
    case ATS_WIFI_CONNECTING:     return "connecting";
    case ATS_WIFI_CONNECTED:      return "connected";
    case ATS_WIFI_ERROR:
    default:                      return "error";
    }
}

static bool needs_new_password(gw_setup_mode_t mode)
{
    return mode == GW_SETUP_RECOVERY || !gw_auth_store_has_password();
}

static esp_err_t state_handler(httpd_req_t *req)
{
    ats_mqtt_settings_t *settings = calloc(1, sizeof(*settings));
    if (settings == NULL) {
        return gw_web_send_error(req, "503 Service Unavailable",
                                 "Geen geheugen vrij");
    }
    if (ats_mqtt_try_get_settings(settings) != ESP_OK) {
        free(settings);
        return gw_web_send_error(req, "503 Service Unavailable",
                                 "Instellingen tijdelijk niet beschikbaar");
    }

    const gw_setup_mode_t mode = gw_setup_mode();
    const bool password_set = gw_auth_store_has_password();
    char address[PORTAL_IP_TEXT_MAX] = "";
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t sta_info;
    if (sta != NULL && esp_netif_get_ip_info(sta, &sta_info) == ESP_OK
            && sta_info.ip.addr != 0) {
        esp_ip4addr_ntoa(&sta_info.ip, address, sizeof(address));
    }

    cJSON *json = cJSON_CreateObject();
    bool ok = json != NULL
        && cJSON_AddStringToObject(json, "mode",
               mode == GW_SETUP_RECOVERY ? "recovery" : "first_run") != NULL
        && cJSON_AddBoolToObject(json, "password_set", password_set) != NULL
        && cJSON_AddBoolToObject(json, "needs_new_password",
                                 needs_new_password(mode)) != NULL
        && cJSON_AddStringToObject(json, "wifi_ssid",
                                   settings->wifi_ssid) != NULL
        && cJSON_AddStringToObject(json, "wifi_status",
               wifi_status_text(ats_mqtt_get_wifi_status())) != NULL
        && (address[0] != '\0'
                ? cJSON_AddStringToObject(json, "address", address)
                : cJSON_AddNullToObject(json, "address")) != NULL;
    gw_web_wipe(settings, sizeof(*settings));
    free(settings);
    if (!ok) {
        cJSON_Delete(json);
        return gw_web_send_error(req, "500 Internal Server Error",
                                 "Geen geheugen vrij");
    }
    return gw_web_send_json(req, "200 OK", json);
}

static esp_err_t get_handler(httpd_req_t *req)
{
    char host[PORTAL_HOST_MAX];
    const bool host_ok = read_host(req, host, sizeof(host));
    char location[PORTAL_HOST_MAX + 16];
    ESP_LOGD(TAG, "HTTP GET host=%s uri=%.80s setup=%d", host_ok ? host : "?",
             req->uri, (int)portal_active(req));

    if (!portal_active(req)) {
        /* Port 80 outside setup: point at the real interface. */
        if (!host_ok) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
            return ESP_OK;
        }
        snprintf(location, sizeof(location), "https://%s/", host);
        return redirect(req, location);
    }

    char ap_ip[PORTAL_IP_TEXT_MAX];
    if (!ap_ip_text(ap_ip, sizeof(ap_ip))) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
        return ESP_OK;
    }
    snprintf(location, sizeof(location), "http://%s/", ap_ip);
    /* Connectivity checks (captive.apple.com, connectivitycheck.gstatic
     * .com, msftconnecttest.com ...) arrive here with their own host
     * name; the redirect makes the phone show the setup page. */
    if (!host_ok || strcmp(host, ap_ip) != 0) {
        return redirect(req, location);
    }

    const char *uri = req->uri;
    const size_t path_length = strcspn(uri, "?#");
    if (path_length == 1 && uri[0] == '/') {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
        httpd_resp_set_hdr(req, "Content-Security-Policy",
                           "frame-ancestors 'none'");
        return httpd_resp_send(req, portal_html_start,
                               portal_html_end - portal_html_start - 1);
    }
    if (path_length == strlen("/portal/state")
            && strncmp(uri, "/portal/state", path_length) == 0) {
        return state_handler(req);
    }
    return redirect(req, location);
}

/* NULL when absent; false (and a 400 sent) when present but not a string
 * of at most max_length bytes. */
static bool optional_string(httpd_req_t *req, const cJSON *json,
                            const char *name, size_t max_length,
                            const char **value)
{
    *value = NULL;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, name);
    if (item == NULL || cJSON_IsNull(item)) {
        return true;
    }
    if (!cJSON_IsString(item) || item->valuestring == NULL
            || strlen(item->valuestring) > max_length) {
        char message[64];
        snprintf(message, sizeof(message), "Veld %s is ongeldig", name);
        gw_web_send_error(req, "400 Bad Request", message);
        return false;
    }
    *value = item->valuestring;
    return true;
}

static esp_err_t setup_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req)) {
        return ESP_OK;
    }
    if (!portal_active(req)) {
        return gw_web_send_error(req, "403 Forbidden",
                                 "Alleen via het setup-netwerk");
    }

    esp_err_t result = ESP_OK;
    cJSON *json = gw_web_read_json(req, &result);
    if (json == NULL) {
        return result;
    }

    const char *new_password = NULL;
    const char *current_password = NULL;
    const char *ssid = NULL;
    const char *wifi_password = NULL;
    if (!optional_string(req, json, "admin_password", GW_AUTH_PASSWORD_MAX,
                         &new_password)
            || !optional_string(req, json, "current_password",
                                GW_AUTH_PASSWORD_MAX, &current_password)
            || !optional_string(req, json, "wifi_ssid",
                                ATS_MQTT_WIFI_SSID_MAX, &ssid)
            || !optional_string(req, json, "wifi_password",
                                ATS_MQTT_WIFI_PASSWORD_MAX, &wifi_password)) {
        gw_web_delete_json(json);
        return ESP_OK;
    }

    const gw_setup_mode_t mode = gw_setup_mode();
    const bool set_password = needs_new_password(mode);
    if (set_password) {
        const size_t length = new_password != NULL ? strlen(new_password) : 0;
        if (length < GW_AUTH_PASSWORD_MIN || length > GW_AUTH_PASSWORD_MAX) {
            gw_web_delete_json(json);
            return gw_web_send_error(req, "400 Bad Request",
                                     "Het wachtwoord moet 10 tot 64 tekens "
                                     "lang zijn");
        }
    } else {
        /* First run with a password already set: an open network must not
         * let anyone nearby redirect the gateway to their own wifi. */
        const uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000);
        if (!gw_auth_limiter_allowed(&s_limiter, now_ms)) {
            gw_web_delete_json(json);
            return gw_web_send_error(req, "429 Too Many Requests",
                                     "Te veel pogingen, probeer het over "
                                     "30 s opnieuw");
        }
        const bool verified = current_password != NULL
            && gw_auth_store_verify(current_password);
        gw_auth_limiter_record(&s_limiter, verified, now_ms);
        if (!verified) {
            gw_web_delete_json(json);
            return gw_web_send_error(req, "403 Forbidden",
                                     "Het huidige wachtwoord klopt niet");
        }
    }
    if (ssid != NULL && ssid[0] == '\0') {
        gw_web_delete_json(json);
        return gw_web_send_error(req, "400 Bad Request",
                                 "Vul de naam van het wifi-netwerk in");
    }

    ats_mqtt_settings_t *settings = NULL;
    if (ssid != NULL) {
        settings = calloc(1, sizeof(*settings));
        if (settings == NULL) {
            gw_web_delete_json(json);
            return gw_web_send_error(req, "503 Service Unavailable",
                                     "Geen geheugen vrij");
        }
        if (ats_mqtt_try_get_settings(settings) != ESP_OK) {
            free(settings);
            gw_web_delete_json(json);
            return gw_web_send_error(req, "503 Service Unavailable",
                                     "Instellingen tijdelijk niet "
                                     "beschikbaar, probeer het opnieuw");
        }
    }

    if (set_password) {
        const esp_err_t set_result =
            gw_auth_store_set_password(new_password);
        if (set_result != ESP_OK) {
            ESP_LOGE(TAG, "could not store the admin password (%s)",
                     esp_err_to_name(set_result));
            if (settings != NULL) {
                gw_web_wipe(settings, sizeof(*settings));
                free(settings);
            }
            gw_web_delete_json(json);
            return gw_web_send_error(req, "500 Internal Server Error",
                                     "Wachtwoord kon niet worden "
                                     "opgeslagen");
        }
        ESP_LOGI(TAG, "admin password set over the setup portal");
    }

    if (settings != NULL) {
        /* An empty password keeps the stored one for the same network; for
         * a different network it means an open network. */
        const bool keep_password = (wifi_password == NULL
                                    || wifi_password[0] == '\0')
            && strcmp(settings->wifi_ssid, ssid) == 0;
        snprintf(settings->wifi_ssid, sizeof(settings->wifi_ssid), "%s",
                 ssid);
        if (!keep_password) {
            snprintf(settings->wifi_password,
                     sizeof(settings->wifi_password), "%s",
                     wifi_password != NULL ? wifi_password : "");
        }
        char error_text[96] = "";
        const esp_err_t save_result =
            ats_mqtt_save_settings(settings, error_text, sizeof(error_text));
        gw_web_wipe(settings, sizeof(*settings));
        free(settings);
        if (save_result != ESP_OK) {
            gw_web_delete_json(json);
            return gw_web_send_error(req, save_result == ESP_ERR_INVALID_ARG
                                              ? "400 Bad Request"
                                              : "503 Service Unavailable",
                                     error_text[0] != '\0'
                                         ? error_text
                                         : "Wifi kon niet worden opgeslagen");
        }
        ESP_LOGI(TAG, "wifi settings saved over the setup portal");
    }
    gw_web_delete_json(json);

    cJSON *reply = cJSON_CreateObject();
    if (reply == NULL || cJSON_AddBoolToObject(reply, "ok", true) == NULL) {
        cJSON_Delete(reply);
        return gw_web_send_empty(req, "204 No Content");
    }
    return gw_web_send_json(req, "200 OK", reply);
}

/* The question name of a query as dotted text, for the log only. */
static void dns_name(const uint8_t *query, size_t length, char *name,
                     size_t capacity)
{
    size_t in = 12;
    size_t out = 0;
    name[0] = '\0';
    while (in < length && query[in] != 0 && query[in] <= 63) {
        const size_t label = query[in++];
        if (in + label > length || out + label + 2 > capacity) {
            break;
        }
        if (out > 0) {
            name[out++] = '.';
        }
        for (size_t i = 0; i < label; i++) {
            const char c = (char)query[in + i];
            name[out++] = (c >= 0x21 && c <= 0x7E) ? c : '?';
        }
        in += label;
        name[out] = '\0';
    }
}

static void dns_task(void *argument)
{
    (void)argument;
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in bind_address = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (fd < 0 || bind(fd, (struct sockaddr *)&bind_address,
                       sizeof(bind_address)) != 0) {
        ESP_LOGE(TAG, "DNS server unavailable (errno %d)", errno);
        if (fd >= 0) {
            close(fd);
        }
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "captive DNS on UDP port %d", DNS_PORT);

    static uint8_t query[GW_DNS_QUERY_MAX];
    static uint8_t reply[GW_DNS_QUERY_MAX + GW_DNS_ANSWER_SIZE];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_length = sizeof(from);
        const int length = recvfrom(fd, query, sizeof(query), 0,
                                    (struct sockaddr *)&from, &from_length);
        if (length <= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        esp_netif_ip_info_t info;
        if (gw_setup_mode() == GW_SETUP_OFF || !ap_info(&info)
                || from.sin_family != AF_INET
                || !gw_api_ip_in_subnet(from.sin_addr.s_addr, info.ip.addr,
                                        info.netmask.addr)) {
            continue;
        }
        uint8_t ip[4];
        memcpy(ip, &info.ip.addr, sizeof(ip));
        const size_t reply_length = gw_dns_build_reply(
            query, (size_t)length, ip, reply, sizeof(reply));
        char name[96];
        dns_name(query, (size_t)length, name, sizeof(name));
        ESP_LOGD(TAG, "DNS %s from " IPSTR " -> %s", name,
                 IP2STR((esp_ip4_addr_t *)&from.sin_addr.s_addr),
                 reply_length > 0 ? "answered" : "dropped");
        if (reply_length > 0) {
            sendto(fd, reply, reply_length, 0, (struct sockaddr *)&from,
                   from_length);
        }
    }
}

esp_err_t gw_portal_start(void)
{
    if (xTaskCreate(dns_task, "gw_dns", DNS_TASK_STACK, NULL,
                    DNS_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start the DNS task");
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = PORTAL_HTTP_PORT;
    config.ctrl_port = PORTAL_CTRL_PORT;
    config.stack_size = PORTAL_STACK_SIZE;
    config.max_open_sockets = PORTAL_MAX_SOCKETS;
    config.lru_purge_enable = true;
    config.max_uri_handlers = 2;
    config.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t result = httpd_start(&s_server, &config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server did not start (%s)",
                 esp_err_to_name(result));
        s_server = NULL;
        return result;
    }
    const httpd_uri_t setup_uri = {
        .uri = "/portal/setup",
        .method = HTTP_POST,
        .handler = setup_handler,
    };
    const httpd_uri_t get_uri = {
        .uri = "/*",
        .method = HTTP_GET,
        .handler = get_handler,
    };
    result = httpd_register_uri_handler(s_server, &setup_uri);
    if (result == ESP_OK) {
        result = httpd_register_uri_handler(s_server, &get_uri);
    }
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "could not register the portal handlers (%s)",
                 esp_err_to_name(result));
        httpd_stop(s_server);
        s_server = NULL;
        return result;
    }
    ESP_LOGI(TAG, "setup portal on HTTP port %d", PORTAL_HTTP_PORT);
    return ESP_OK;
}
