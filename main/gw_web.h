#pragma once

#include <stdbool.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

/*
 * HTTPS web interface on port 443. The server certificate is the pairing
 * identity (the same self-signed P-256 certificate the wireless master
 * presents), so browsers show a warning once. Call after
 * gw_setup_start_if_needed(): the setup access point may be the only
 * network, and the server serves it as well as the station.
 */
esp_err_t gw_web_start(void);

/* ------------------------------------------------------------------
 * Shared with the API handlers in gw_api.c. All of this runs on the one
 * httpd task, which is what serialises the handlers (and the global login
 * limiter in gw_web.c) without a lock.
 * ---------------------------------------------------------------- */

/* Register the API handlers; gw_web_start() calls this once. */
esp_err_t gw_api_register(httpd_handle_t server);

/* Restart the gateway API_REBOOT_DELAY (0.5 s) from now, after the response
 * has gone out. A second call while counting down is a no-op. */
esp_err_t gw_api_schedule_restart(void);

/* /api/capture routes, see gw_capture.c. */
esp_err_t gw_capture_register(httpd_handle_t server);

/* POST /api/firmware, see gw_firmware.c. */
esp_err_t gw_firmware_upload_handler(httpd_req_t *req);

/* CSRF guard for every POST, PUT and DELETE handler; call it first, before
 * gw_web_authorize(), so a forged request neither costs a PBKDF2 run nor
 * counts against the login limiter. Requires the header
 * "X-ATS-Request: 1" and, when the request has a body, a Content-Type of
 * application/json (parameters allowed). True when the request may
 * proceed; otherwise a 403 (header missing) or 415 (wrong content type)
 * has been sent and the handler must return ESP_OK. */
bool gw_web_check_request(httpd_req_t *req);

/* HTTP Basic check for user "admin". True when the request may proceed.
 * Otherwise a 401 (bad or missing credentials), 403 (no admin password
 * set yet) or 429 (too many failures) has been sent and the handler must
 * return ESP_OK without sending anything else. */
bool gw_web_authorize(httpd_req_t *req);

/* True when the client reached us over the setup access point: the local
 * address of the connection is the AP's own address and the peer lies in
 * the AP subnet. Checking the local side as well keeps a LAN that happens
 * to use 192.168.4.0/24 from counting as the setup network. */
bool gw_web_from_setup_network(httpd_req_t *req);

/* Send body (takes ownership and deletes it) as application/json with the
 * given status line, e.g. "200 OK". */
esp_err_t gw_web_send_json(httpd_req_t *req, const char *status, cJSON *body);

/* Send {"error": message} with the given status line. */
esp_err_t gw_web_send_error(httpd_req_t *req, const char *status,
                            const char *message);

/* Send an empty response, e.g. "204 No Content". */
esp_err_t gw_web_send_empty(httpd_req_t *req, const char *status);

/*
 * Read the request body (at most GW_WEB_BODY_MAX bytes) and parse it as a
 * JSON object. On success returns the object and sets *result to ESP_OK.
 * On failure returns NULL and sets *result to what the handler must
 * return: ESP_OK after an error response (400/413) was sent, ESP_FAIL when
 * the connection broke and httpd should close it (a body that stalls past
 * three receive-timeout retries is answered with 408 first). The raw body is wiped
 * before it is freed because it can hold passwords; callers holding
 * password strings from the parsed object wipe those too
 * (gw_web_delete_json).
 */
#define GW_WEB_BODY_MAX 4096
cJSON *gw_web_read_json(httpd_req_t *req, esp_err_t *result);

/* Wipe every string in the tree, then delete it. */
void gw_web_delete_json(cJSON *json);

/* Overwrite size bytes with zeros in a way the compiler keeps. */
void gw_web_wipe(void *data, size_t size);
