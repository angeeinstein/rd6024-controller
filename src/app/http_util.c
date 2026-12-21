#include "http_util.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "admin.h"
#include "esp_timer.h"
#include "json_depth.h"
#include "mem.h"

const char *http_status_line(int status) {
    switch (status) {
        case 200: return "200 OK";
        case 202: return "202 Accepted";
        case 400: return "400 Bad Request";
        case 401: return "401 Unauthorized";
        case 403: return "403 Forbidden";
        case 404: return "404 Not Found";
        case 405: return "405 Method Not Allowed";
        case 408: return "408 Request Timeout";
        case 409: return "409 Conflict";
        case 413: return "413 Payload Too Large";
        case 421: return "421 Misdirected Request";
        case 422: return "422 Unprocessable Entity";
        case 429: return "429 Too Many Requests";
        case 502: return "502 Bad Gateway";
        case 503: return "503 Service Unavailable";
        case 507: return "507 Insufficient Storage";
        default: return "500 Internal Server Error";
    }
}

esp_err_t http_send_json(httpd_req_t *req, int status, const char *json, size_t len) {
    httpd_resp_set_status(req, http_status_line(status));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, len == 0 ? HTTPD_RESP_USE_STRLEN : (ssize_t)len);
}

esp_err_t http_send_cjson(httpd_req_t *req, int status, cJSON *obj) {
    if (obj == NULL) {
        return http_send_error(req, 500, "Out of memory.");
    }
    char *text = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (text == NULL) {
        return http_send_error(req, 500, "Out of memory.");
    }
    esp_err_t err = http_send_json(req, status, text, 0);
    cJSON_free(text);
    return err;
}

esp_err_t http_send_error(httpd_req_t *req, int status, const char *msg) {
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return http_send_json(req, status, "{\"error\":\"Out of memory.\"}", 0);
    }
    cJSON_AddStringToObject(o, "error", msg != NULL && msg[0] ? msg : "Something went wrong.");
    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (text == NULL) {
        return http_send_json(req, status, "{\"error\":\"Out of memory.\"}", 0);
    }
    esp_err_t err = http_send_json(req, status, text, 0);
    cJSON_free(text);
    return err;
}

esp_err_t http_send_ok(httpd_req_t *req) {
    return http_send_json(req, 200, "{\"ok\":true}", 0);
}

// A refused body: the answer goes out with "Connection: close", and the caller returns ESP_FAIL,
// so httpd closes the socket instead of reading (draining) the rest of the body first. A client
// that announced 1 GB, or sends one byte every few seconds, cannot hold the single httpd task (and
// with it network STOP) for longer than the deadline.
static void refuse_body(httpd_req_t *req, int status, const char *msg) {
    httpd_resp_set_hdr(req, "Connection", "close");
    http_send_error(req, status, msg);
}

char *http_read_body(httpd_req_t *req, size_t max) {
    size_t total = req->content_len;
    if (total > max) {
        refuse_body(req, 413, "The request is too large.");
        return NULL;
    }
    char *buf = mem_alloc_ext(total + 1);
    if (buf == NULL) {
        refuse_body(req, 500, "Out of memory.");
        return NULL;
    }
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)HTTP_BODY_DEADLINE_MS * 1000;
    size_t got = 0;
    while (got < total) {
        if (esp_timer_get_time() > deadline_us) {
            free(buf);
            refuse_body(req, 408, "The request body did not arrive in time.");
            return NULL;
        }
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            // Give up at once: these bodies are JSON objects that arrive in a few packets, so one
            // receive timeout (httpd's recv_wait_timeout) is already abnormal. Retrying would let
            // one stalled client block the single httpd task, and with it every other request and
            // both network STOP paths. (The OTA upload has its own bounded retry count.)
            free(buf);
            refuse_body(req, 408, "The request body did not arrive in time.");
            return NULL;
        }
        if (r <= 0) {
            free(buf);
            refuse_body(req, 400, "The request body could not be read.");
            return NULL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    // cJSON recurses once per level (about 64 bytes of stack): a deep body would overflow the httpd
    // task's stack before any check of its content. Measured first (core/json_depth.h).
    if (rdc_json_depth(buf, got) > RDC_JSON_MAX_DEPTH) {
        free(buf);
        refuse_body(req, 400, "The request nests lists or objects more than 32 levels deep.");
        return NULL;
    }
    return buf;
}

cJSON *http_read_json(httpd_req_t *req, size_t max) {
    char *body = http_read_body(req, max);
    if (body == NULL) {
        return NULL;
    }
    cJSON *o = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsObject(o)) {
        cJSON_Delete(o);
        refuse_body(req, 400, "The request body is not a JSON object.");
        return NULL;
    }
    return o;
}

bool http_require_admin(httpd_req_t *req) {
    if (admin_check(req)) {
        return true;
    }
    http_send_error(req, 401, "This needs the admin PIN.");
    return false;
}

void http_url_decode(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else if (*p == '+') {
            *o++ = ' ';
        } else {
            *o++ = *p;
        }
    }
    *o = '\0';
}

bool http_query_str(httpd_req_t *req, const char *key, char *out, size_t len) {
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || len == 0) {
        return false;
    }
    char *q = mem_alloc_ext(qlen + 1);
    if (q == NULL) {
        return false;
    }
    bool ok = httpd_req_get_url_query_str(req, q, qlen + 1) == ESP_OK &&
              httpd_query_key_value(q, key, out, len) == ESP_OK;
    free(q);
    if (ok) {
        http_url_decode(out);
    }
    return ok;
}

int http_chunk_writer(void *ctx, const char *data, size_t len) {
    return httpd_resp_send_chunk((httpd_req_t *)ctx, data, (ssize_t)len) == ESP_OK ? 0 : -1;
}

// ---- async answers ---------------------------------------------------------------------------------

struct http_async_token {
    atomic_bool cancelled;
    atomic_int refs; // the connection's and the worker's
};

static void token_drop(http_async_token_t *t) {
    if (atomic_fetch_sub(&t->refs, 1) == 1) {
        free(t);
    }
}

// httpd's free function of the session context: the connection is gone (or a newer token took its
// place, once this request was answered).
static void token_connection_closed(void *ctx) {
    http_async_token_t *t = (http_async_token_t *)ctx;
    atomic_store(&t->cancelled, true);
    token_drop(t);
}

http_async_token_t *http_async_token_new(httpd_req_t *req) {
    const int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        return NULL;
    }
    http_async_token_t *t = malloc(sizeof(*t));
    if (t == NULL) {
        return NULL;
    }
    atomic_init(&t->cancelled, false);
    atomic_init(&t->refs, 2);
    httpd_sess_set_ctx(req->handle, fd, t, token_connection_closed);
    return t;
}

bool http_async_token_cancelled(http_async_token_t *t) {
    return t != NULL && atomic_load(&t->cancelled);
}

void http_async_token_release(http_async_token_t *t) {
    if (t != NULL) {
        token_drop(t);
    }
}

void http_async_finish(httpd_req_t *req, http_async_token_t *t) {
    if (http_async_token_cancelled(t)) {
        free(req->aux); // what httpd_req_async_handler_begin allocated, without the session's flag
        free(req);
    } else {
        httpd_req_async_handler_complete(req);
    }
    http_async_token_release(t);
}
