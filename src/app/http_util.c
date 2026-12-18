#include "http_util.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "admin.h"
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

char *http_read_body(httpd_req_t *req, size_t max) {
    size_t total = req->content_len;
    if (total > max) {
        http_send_error(req, 413, "The request is too large.");
        return NULL;
    }
    char *buf = mem_alloc_ext(total + 1);
    if (buf == NULL) {
        http_send_error(req, 500, "Out of memory.");
        return NULL;
    }
    size_t got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            // Give up at once: these bodies are small JSON objects that arrive in one or two
            // packets, so one receive timeout (httpd's recv_wait_timeout) is already abnormal.
            // Retrying would let one stalled client block the single httpd task, and with it
            // every other request and both network STOP paths. (The OTA upload has its own
            // bounded retry count.)
            free(buf);
            http_send_error(req, 408, "The request body did not arrive in time.");
            return NULL;
        }
        if (r <= 0) {
            free(buf);
            http_send_error(req, 400, "The request body could not be read.");
            return NULL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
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
        http_send_error(req, 400, "The request body is not a JSON object.");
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
