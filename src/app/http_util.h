#pragma once

// Helpers shared by the HTTP handlers: JSON answers in the api.md format (errors as
// {"error": "<sentence>"}, Cache-Control: no-store on everything), body and query parsing.

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_BODY_MAX 4096 // ordinary JSON bodies

// "200 OK", "409 Conflict", ... (unknown codes map to "500 Internal Server Error").
const char *http_status_line(int status);

// Sends a JSON text with the given status. len 0 = strlen.
esp_err_t http_send_json(httpd_req_t *req, int status, const char *json, size_t len);

// Prints and sends a cJSON object, then deletes it. NULL sends 500.
esp_err_t http_send_cjson(httpd_req_t *req, int status, cJSON *obj);

// {"error": msg}
esp_err_t http_send_error(httpd_req_t *req, int status, const char *msg);

// 200 {"ok": true}
esp_err_t http_send_ok(httpd_req_t *req);

// Reads the whole body into a NUL-terminated buffer (PSRAM). Returns NULL after sending an error
// answer itself (400 unreadable, 413 too large). An empty body gives "".
char *http_read_body(httpd_req_t *req, size_t max);

// Reads and parses a JSON object body. NULL after sending 400/413 itself.
cJSON *http_read_json(httpd_req_t *req, size_t max);

// Sends 401 and returns false unless the request carries a valid admin session.
bool http_require_admin(httpd_req_t *req);

// Query parameter, URL-decoded. False if absent.
bool http_query_str(httpd_req_t *req, const char *key, char *out, size_t len);

// Decodes %XX and '+' in place.
void http_url_decode(char *s);

// psu_write_fn that sends one chunk of a chunked answer; ctx is the httpd_req_t.
int http_chunk_writer(void *ctx, const char *data, size_t len);

#ifdef __cplusplus
}
#endif
