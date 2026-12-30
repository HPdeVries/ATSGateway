#include "gw_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "mbedtls/platform_util.h"

#include "ats_mqtt.h"
#include "ats_pairing.h"
#include "gw_api_util.h"
#include "gw_auth.h"
#include "gw_auth_store.h"

static const char *TAG = "gw_web";

/* TLS handshake, PBKDF2 (gw_auth_store_verify) and cJSON all run on the
 * httpd task. 10 KB is esp_https_server's default and the starting point;
 * the stack stays in internal RAM because handlers write NVS, which
 * disables the cache that PSRAM stacks depend on. */
#define GW_WEB_STACK_SIZE        10240
/* Each TLS session costs ~40 KB of buffers (in PSRAM here, see
 * sdkconfig.defaults); there is one administrator. */
#define GW_WEB_MAX_SOCKETS       3
#define GW_WEB_MAX_URI_HANDLERS  20
#define GW_WEB_AUTH_HEADER_MAX   160
#define GW_WEB_ADMIN_USER        "admin"
/* Longer than any Content-Type the page sends; a longer one fails. */
#define GW_WEB_CONTENT_TYPE_MAX  64
/* A client that stalls mid-body gets this many socket timeouts (5 s each
 * by default) before the request is answered with 408 and dropped. */
#define GW_WEB_RECV_TIMEOUT_RETRIES 3

static httpd_handle_t s_server;
/* One administrator, so one global limiter: five failures in a row lock
 * every client out for 30 s. Only the httpd task touches it, and httpd
 * runs one handler at a time, so it needs no lock. */
static gw_auth_limiter_t s_limiter;

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

void gw_web_wipe(void *data, size_t size)
{
    if (data != NULL && size > 0) {
        mbedtls_platform_zeroize(data, size);
    }
}

static void set_common_headers(httpd_req_t *req, const char *status)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* No framing anywhere: a framed page could be clickjacked into
     * pressing a button. frame-ancestors only, so the inline script and
     * style of the page keep working. */
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
                       "frame-ancestors 'none'");
}

esp_err_t gw_web_send_json(httpd_req_t *req, const char *status, cJSON *body)
{
    char *text = body != NULL ? cJSON_PrintUnformatted(body) : NULL;
    cJSON_Delete(body);
    if (text == NULL) {
        set_common_headers(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Onvoldoende geheugen\"}");
    }
    set_common_headers(req, status);
    httpd_resp_set_type(req, "application/json");
    const esp_err_t result = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return result;
}

esp_err_t gw_web_send_error(httpd_req_t *req, const char *status,
                            const char *message)
{
    cJSON *body = cJSON_CreateObject();
    if (body != NULL && cJSON_AddStringToObject(body, "error", message)
            == NULL) {
        cJSON_Delete(body);
        body = NULL;
    }
    return gw_web_send_json(req, status, body);
}

esp_err_t gw_web_send_empty(httpd_req_t *req, const char *status)
{
    set_common_headers(req, status);
    return httpd_resp_send(req, NULL, 0);
}

static void send_unauthorized(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "WWW-Authenticate",
                       "Basic realm=\"ATS Gateway\"");
    (void)gw_web_send_error(req, "401 Unauthorized", "Aanmelden vereist");
}

bool gw_web_check_request(httpd_req_t *req)
{
    /* A header longer than the one valid value reads back truncated or
     * not at all, and fails either way. */
    char marker[4] = "";
    const bool marked =
        httpd_req_get_hdr_value_str(req, GW_API_REQUEST_HEADER, marker,
                                    sizeof(marker)) == ESP_OK
        && gw_api_request_header_ok(marker);
    if (!marked) {
        (void)gw_web_send_error(req, "403 Forbidden",
                                "Aanvraag geweigerd: kopregel "
                                GW_API_REQUEST_HEADER " ontbreekt");
        return false;
    }
    if (req->content_len > 0) {
        char type[GW_WEB_CONTENT_TYPE_MAX] = "";
        const bool json =
            httpd_req_get_hdr_value_str(req, "Content-Type", type,
                                        sizeof(type)) == ESP_OK
            && gw_api_content_type_is_json(type);
        if (!json) {
            (void)gw_web_send_error(req, "415 Unsupported Media Type",
                                    "Aanvraag geweigerd: alleen "
                                    "application/json wordt aangenomen");
            return false;
        }
    }
    return true;
}

bool gw_web_authorize(httpd_req_t *req)
{
    if (!gw_auth_store_has_password()) {
        (void)gw_web_send_error(req, "403 Forbidden",
                                "Stel eerst een wachtwoord in via het "
                                "setup-netwerk");
        return false;
    }

    const uint64_t now = now_ms();
    if (!gw_auth_limiter_allowed(&s_limiter, now)) {
        /* Locked: no verify and no record, so waiting is the only way out
         * and a locked-out guess costs no PBKDF2 time. */
        uint64_t remaining_ms = s_limiter.locked_until_ms > now
                              ? s_limiter.locked_until_ms - now : 0;
        if (remaining_ms > GW_AUTH_LOCKOUT_MS) {
            remaining_ms = GW_AUTH_LOCKOUT_MS;
        }
        char retry_after[8];
        snprintf(retry_after, sizeof(retry_after), "%u",
                 (unsigned)((remaining_ms + 999) / 1000));
        httpd_resp_set_hdr(req, "Retry-After", retry_after);
        (void)gw_web_send_error(req, "429 Too Many Requests",
                                "Te veel mislukte pogingen; probeer het "
                                "over 30 seconden opnieuw");
        return false;
    }

    const size_t header_length =
        httpd_req_get_hdr_value_len(req, "Authorization");
    if (header_length == 0) {
        /* A browser's first request carries no credentials; answering it
         * with the challenge is not a failed login. */
        send_unauthorized(req);
        return false;
    }

    char header[GW_WEB_AUTH_HEADER_MAX];
    char user[sizeof(GW_WEB_ADMIN_USER) + 1] = "";
    char password[GW_AUTH_PASSWORD_MAX + 1] = "";
    bool ok = header_length < sizeof(header)
           && httpd_req_get_hdr_value_str(req, "Authorization", header,
                                          sizeof(header)) == ESP_OK
           && gw_auth_parse_basic(header, user, sizeof(user), password,
                                  sizeof(password))
           && strcmp(user, GW_WEB_ADMIN_USER) == 0;
    /* Verify even when the user name or header is wrong, so every
     * failure costs the same PBKDF2 time. */
    ok = gw_auth_store_verify(password) && ok;
    gw_web_wipe(header, sizeof(header));
    gw_web_wipe(password, sizeof(password));

    gw_auth_limiter_record(&s_limiter, ok, now_ms());
    if (!ok) {
        ESP_LOGW(TAG, "rejected admin login (%u in a row)",
                 (unsigned)s_limiter.failures);
        send_unauthorized(req);
    }
    return ok;
}

/* IPv4 address of a socket address in network order; the dual-stack httpd
 * socket reports IPv4 clients as IPv4-mapped IPv6. */
static bool ipv4_of(const struct sockaddr_storage *address, uint32_t *ip)
{
    if (address->ss_family == AF_INET) {
        *ip = ((const struct sockaddr_in *)address)->sin_addr.s_addr;
        return true;
    }
#if CONFIG_LWIP_IPV6
    if (address->ss_family == AF_INET6) {
        const uint8_t *bytes =
            ((const struct sockaddr_in6 *)address)->sin6_addr.s6_addr;
        static const uint8_t mapped_prefix[12] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff,
        };
        if (memcmp(bytes, mapped_prefix, sizeof(mapped_prefix)) != 0) {
            return false;
        }
        memcpy(ip, bytes + 12, sizeof(*ip));
        return true;
    }
#endif
    return false;
}

bool gw_web_from_setup_network(httpd_req_t *req)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ap_info;
    if (ap == NULL || esp_netif_get_ip_info(ap, &ap_info) != ESP_OK) {
        return false;
    }

    const int socket_fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage peer;
    struct sockaddr_storage local;
    socklen_t peer_length = sizeof(peer);
    socklen_t local_length = sizeof(local);
    uint32_t peer_ip = 0;
    uint32_t local_ip = 0;
    if (socket_fd < 0
            || getpeername(socket_fd, (struct sockaddr *)&peer,
                           &peer_length) != 0
            || getsockname(socket_fd, (struct sockaddr *)&local,
                           &local_length) != 0
            || !ipv4_of(&peer, &peer_ip) || !ipv4_of(&local, &local_ip)) {
        return false;
    }
    return local_ip == ap_info.ip.addr
        && gw_api_ip_in_subnet(peer_ip, ap_info.ip.addr,
                               ap_info.netmask.addr);
}

static void wipe_strings(cJSON *item)
{
    for (; item != NULL; item = item->next) {
        if (item->valuestring != NULL) {
            gw_web_wipe(item->valuestring, strlen(item->valuestring));
        }
        /* Depth is bounded by CONFIG_CJSON_NESTING_LIMIT. */
        wipe_strings(item->child);
    }
}

void gw_web_delete_json(cJSON *json)
{
    wipe_strings(json);
    cJSON_Delete(json);
}

cJSON *gw_web_read_json(httpd_req_t *req, esp_err_t *result)
{
    *result = ESP_OK;
    if (req->content_len == 0) {
        (void)gw_web_send_error(req, "400 Bad Request", "Lege aanvraag");
        return NULL;
    }
    if (req->content_len > GW_WEB_BODY_MAX) {
        (void)gw_web_send_error(req, "413 Content Too Large",
                                "Aanvraag is te groot");
        return NULL;
    }

    const size_t length = req->content_len;
    char *body = malloc(length + 1);
    if (body == NULL) {
        (void)gw_web_send_error(req, "500 Internal Server Error",
                                "Onvoldoende geheugen");
        return NULL;
    }
    size_t received = 0;
    unsigned timeouts = 0;
    while (received < length) {
        const int count = httpd_req_recv(req, body + received,
                                         length - received);
        if (count == HTTPD_SOCK_ERR_TIMEOUT
                && ++timeouts <= GW_WEB_RECV_TIMEOUT_RETRIES) {
            continue;
        }
        if (count == HTTPD_SOCK_ERR_TIMEOUT) {
            gw_web_wipe(body, received);
            free(body);
            (void)gw_web_send_error(req, "408 Request Timeout",
                                    "Aanvraag niet op tijd ontvangen");
            *result = ESP_FAIL;
            return NULL;
        }
        if (count <= 0) {
            gw_web_wipe(body, received);
            free(body);
            *result = ESP_FAIL;
            return NULL;
        }
        received += (size_t)count;
    }
    body[length] = '\0';

    cJSON *json = cJSON_ParseWithLength(body, length);
    gw_web_wipe(body, length);
    free(body);
    if (!cJSON_IsObject(json)) {
        gw_web_delete_json(json);
        (void)gw_web_send_error(req, "400 Bad Request", "Ongeldige JSON");
        return NULL;
    }
    return json;
}

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static esp_err_t index_handler(httpd_req_t *req)
{
    set_common_headers(req, "200 OK");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* EMBED_TXTFILES appends a NUL; do not send it. */
    return httpd_resp_send(req, index_html_start,
                           (ssize_t)(index_html_end - index_html_start - 1));
}

esp_err_t gw_web_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    ats_pairing_identity_t *identity = calloc(1, sizeof(*identity));
    if (identity == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const ats_pairing_status_t identity_status =
        ats_pairing_identity_load_or_create(ats_mqtt_get_device_id(),
                                            identity);
    if (identity_status != ATS_PAIRING_OK) {
        ESP_LOGE(TAG, "device identity unavailable (%d); no web interface",
                 (int)identity_status);
        gw_web_wipe(identity, sizeof(*identity));
        free(identity);
        return ESP_FAIL;
    }

    httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
    /* mbedTLS parses PEM only with the terminating NUL included in the
     * length; httpd_ssl_start() copies both buffers. */
    config.servercert = (const uint8_t *)identity->certificate_pem;
    config.servercert_len = strlen(identity->certificate_pem) + 1;
    config.prvtkey_pem = (const uint8_t *)identity->private_key_pem;
    config.prvtkey_len = strlen(identity->private_key_pem) + 1;
    config.httpd.stack_size = GW_WEB_STACK_SIZE;
    config.httpd.max_open_sockets = GW_WEB_MAX_SOCKETS;
    /* A browser that keeps an idle connection open must not lock the
     * administrator out: the least recently used session gives way. */
    config.httpd.lru_purge_enable = true;
    config.httpd.max_uri_handlers = GW_WEB_MAX_URI_HANDLERS;
    config.httpd.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t result = httpd_ssl_start(&s_server, &config);
    gw_web_wipe(identity, sizeof(*identity));
    free(identity);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "HTTPS server did not start (%s)",
                 esp_err_to_name(result));
        s_server = NULL;
        return result;
    }

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_handler,
    };
    result = httpd_register_uri_handler(s_server, &index_uri);
    if (result == ESP_OK) {
        result = gw_api_register(s_server);
    }
    if (result == ESP_OK) {
        result = gw_capture_register(s_server);
    }
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "could not register the web handlers (%s)",
                 esp_err_to_name(result));
        httpd_ssl_stop(s_server);
        s_server = NULL;
        return result;
    }
    ESP_LOGI(TAG, "HTTPS web interface on port 443 (internal heap free %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}
