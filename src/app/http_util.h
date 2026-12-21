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

// The whole body must arrive within this, however slowly it comes.
#define HTTP_BODY_DEADLINE_MS 10000

// Reads the whole body into a NUL-terminated buffer (PSRAM). Returns NULL after sending an error
// answer itself with "Connection: close" (400 unreadable or nested more than 32 levels deep, 408
// too slow, 413 too large): the handler must then return ESP_FAIL, so httpd closes the socket
// instead of reading the rest of the body. An empty body gives "".
char *http_read_body(httpd_req_t *req, size_t max);

// Reads and parses a JSON object body. NULL after answering as http_read_body (also 400 for a
// body that is not a JSON object): return ESP_FAIL then.
cJSON *http_read_json(httpd_req_t *req, size_t max);

// Sends 401 and returns false unless the request carries a valid admin session.
bool http_require_admin(httpd_req_t *req);

// Query parameter, URL-decoded. False if absent.
bool http_query_str(httpd_req_t *req, const char *key, char *out, size_t len);

// Decodes %XX and '+' in place.
void http_url_decode(char *s);

// A request answered later by a worker (httpd_req_async_handler_begin) must not answer at all once
// its client went away: httpd may give the socket number to the next client meanwhile (IDF 5.2).
// The token is tied to the connection (httpd's session context): its connection closing marks it
// cancelled. Create it in the handler before the async begin (NULL without memory: never
// cancelled); the worker checks it before answering, then releases it.
typedef struct http_async_token http_async_token_t;
http_async_token_t *http_async_token_new(httpd_req_t *req);
bool http_async_token_cancelled(http_async_token_t *t);
void http_async_token_release(http_async_token_t *t);
// Ends an async request: httpd_req_async_handler_complete, except for a cancelled token. Then the
// client is gone and the socket's slot may belong to another client (IDF 5.2), and complete would
// write that slot's "in use" flag; the copy is freed without touching it. Releases the token.
void http_async_finish(httpd_req_t *req, http_async_token_t *t);

// psu_write_fn that sends one chunk of a chunked answer; ctx is the httpd_req_t.
int http_chunk_writer(void *ctx, const char *data, size_t len);

#ifdef __cplusplus
}
#endif
