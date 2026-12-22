// Supply part of the REST API (docs/spec/api.md: Control, Supply, Limits, History, Simulator).
// Every handler goes through the psu service seam (psu_service.h); none knows the supply itself.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api.h"
#include "http_util.h"
#include "mem.h"
#include "psu_service.h"

#define RESP_LEN 4096
#define ERR_LEN 160

// Sends a command's result: 200 with `resp` (or {"ok":true}), else {"error": err}.
static esp_err_t send_result(httpd_req_t *req, int status, const char *resp, const char *err) {
    if (status == 200) {
        return resp != NULL && resp[0] != '\0' ? http_send_json(req, 200, resp, 0)
                                               : http_send_ok(req);
    }
    return http_send_error(req, status, err);
}

// Sends what a writer function produced (GET endpoints).
static esp_err_t send_writer(httpd_req_t *req, int (*fn)(char *, size_t)) {
    char *buf = mem_alloc_ext(RESP_LEN);
    if (buf == NULL) {
        return http_send_error(req, 500, "Out of memory.");
    }
    int n = fn(buf, RESP_LEN);
    esp_err_t r = n > 0 ? http_send_json(req, 200, buf, (size_t)n)
                        : http_send_error(req, 500, "The answer did not fit.");
    free(buf);
    return r;
}

// Reads the body for a command that takes one. NULL after an error answer was sent.
static char *body(httpd_req_t *req) {
    return http_read_body(req, HTTP_BODY_MAX);
}

// "/api/supply/presets/<n>[/recall]" -> n (1..9), or 0.
static int preset_from_path(httpd_req_t *req, bool *recall) {
    const char *p = req->uri + strlen("/api/supply/presets/");
    char *end;
    long n = strtol(p, &end, 10);
    *recall = strncmp(end, "/recall", 7) == 0 && (end[7] == '\0' || end[7] == '?');
    bool plain = *end == '\0' || *end == '?';
    if (end == p || n < 1 || n > 9 || (!plain && !*recall)) {
        return 0;
    }
    return (int)n;
}

// ------------------------------------------------------------------------------------------------
// Control

static esp_err_t handler_output(httpd_req_t *req) {
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char *resp = mem_alloc_ext(RESP_LEN);
    if (resp == NULL) {
        free(b);
        return http_send_error(req, 500, "Out of memory.");
    }
    resp[0] = '\0';
    char err[ERR_LEN] = "";
    int status = psu_service_set_output(PSU_SRC_WEB, b, resp, RESP_LEN, err, sizeof(err));
    free(b);
    esp_err_t r = send_result(req, status, resp, err);
    free(resp);
    return r;
}

static esp_err_t handler_stop(httpd_req_t *req) {
    psu_service_stop(PSU_SRC_WEB); // no preconditions, no body needed
    return http_send_ok(req);
}

static esp_err_t handler_stop_release(httpd_req_t *req) {
    char err[ERR_LEN] = "";
    return send_result(req, psu_service_stop_release(PSU_SRC_WEB, err, sizeof(err)), NULL, err);
}

static esp_err_t handler_local(httpd_req_t *req) {
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(o, "on");
    if (!cJSON_IsBool(on)) {
        cJSON_Delete(o);
        return http_send_error(req, 400, "Send {\"on\": true} or {\"on\": false}.");
    }
    bool value = cJSON_IsTrue(on);
    cJSON_Delete(o);
    char err[ERR_LEN] = "";
    return send_result(req, psu_service_set_local(PSU_SRC_WEB, value, err, sizeof(err)), NULL, err);
}

static esp_err_t handler_protection_set(httpd_req_t *req) {
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[ERR_LEN] = "";
    int status = psu_service_protection_set(PSU_SRC_WEB, b, err, sizeof(err));
    free(b);
    return send_result(req, status, NULL, err);
}

static esp_err_t handler_protection_reset(httpd_req_t *req) {
    char err[ERR_LEN] = "";
    return send_result(req, psu_service_protection_reset(PSU_SRC_WEB, err, sizeof(err)), NULL,
                       err);
}

// ------------------------------------------------------------------------------------------------
// Supply

static esp_err_t handler_supply_get(httpd_req_t *req) {
    return send_writer(req, psu_service_supply_json);
}

static esp_err_t handler_supply_settings(httpd_req_t *req) {
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[ERR_LEN] = "";
    int status = psu_service_supply_settings(PSU_SRC_WEB, b, err, sizeof(err));
    free(b);
    return send_result(req, status, NULL, err);
}

static esp_err_t handler_preset_put(httpd_req_t *req) {
    bool recall;
    int n = preset_from_path(req, &recall);
    if (n == 0 || recall) {
        return http_send_error(req, 404, "Presets are numbered 1 to 9.");
    }
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[ERR_LEN] = "";
    int status = psu_service_preset_put(PSU_SRC_WEB, n, b, err, sizeof(err));
    free(b);
    return send_result(req, status, NULL, err);
}

static esp_err_t handler_preset_recall(httpd_req_t *req) {
    bool recall;
    int n = preset_from_path(req, &recall);
    if (n == 0 || !recall) {
        return http_send_error(req, 404, "There is no such API endpoint.");
    }
    char err[ERR_LEN] = "";
    return send_result(req, psu_service_preset_recall(PSU_SRC_WEB, n, err, sizeof(err)), NULL,
                       err);
}

static esp_err_t handler_clock_put(httpd_req_t *req) {
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[ERR_LEN] = "";
    int status = psu_service_clock_put(PSU_SRC_WEB, b, err, sizeof(err));
    free(b);
    return send_result(req, status, NULL, err);
}

static esp_err_t handler_clock_sync(httpd_req_t *req) {
    char err[ERR_LEN] = "";
    return send_result(req, psu_service_clock_sync(PSU_SRC_WEB, err, sizeof(err)), NULL, err);
}

// ------------------------------------------------------------------------------------------------
// Limits, history, simulator

static esp_err_t handler_limits_get(httpd_req_t *req) {
    return send_writer(req, psu_service_limits_json);
}

static esp_err_t handler_limits_put(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[ERR_LEN] = "";
    int status = psu_service_limits_put(PSU_SRC_WEB, b, err, sizeof(err));
    free(b);
    return send_result(req, status, NULL, err);
}

static esp_err_t handler_history(httpd_req_t *req) {
    char v[24];
    int64_t since_ms = -1;
    int max_points = 0;
    if (http_query_str(req, "since_ms", v, sizeof(v))) {
        since_ms = strtoll(v, NULL, 10);
    }
    if (http_query_str(req, "max_points", v, sizeof(v))) {
        max_points = atoi(v);
    }
    char *channels = mem_alloc_ext(512);
    if (channels == NULL) {
        return http_send_error(req, 500, "Out of memory.");
    }
    bool have_channels = http_query_str(req, "channels", channels, 512);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char err[ERR_LEN] = "";
    int status = psu_service_history(since_ms, have_channels ? channels : NULL, max_points,
                                     http_chunk_writer, req, err, sizeof(err));
    free(channels);
    if (status != 200) {
        return http_send_error(req, status, err); // nothing was written yet (seam contract)
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

// POST /api/sim {"enabled", "model"?, "load_ohms"?} (admin): the simulated supply instead of the
// UART. In simulator mode nothing is polled on the real line, but a STOP is still sent there as
// one "output off" write (register 18 = 0), so a real supply left connected cannot stay on
// unwatched. Switching to the simulator is refused while the real output is on, unknown, or
// writes to it are still queued.
static esp_err_t handler_sim(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    char *b = body(req);
    if (b == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[ERR_LEN] = "";
    int status = psu_service_sim(PSU_SRC_WEB, b, err, sizeof(err));
    free(b);
    return send_result(req, status, NULL, err);
}

// ------------------------------------------------------------------------------------------------

const httpd_uri_t API_PSU_ROUTES[] = {
    {.uri = "/api/output", .method = HTTP_POST, .handler = handler_output},
    {.uri = "/api/stop", .method = HTTP_POST, .handler = handler_stop},
    {.uri = "/api/stop/release", .method = HTTP_POST, .handler = handler_stop_release},
    {.uri = "/api/local", .method = HTTP_POST, .handler = handler_local},
    {.uri = "/api/protection/reset", .method = HTTP_POST, .handler = handler_protection_reset},
    {.uri = "/api/protection", .method = HTTP_PUT, .handler = handler_protection_set},
    {.uri = "/api/supply", .method = HTTP_GET, .handler = handler_supply_get},
    {.uri = "/api/supply/settings", .method = HTTP_PUT, .handler = handler_supply_settings},
    {.uri = "/api/supply/presets/*", .method = HTTP_PUT, .handler = handler_preset_put},
    {.uri = "/api/supply/presets/*", .method = HTTP_POST, .handler = handler_preset_recall},
    {.uri = "/api/supply/clock", .method = HTTP_PUT, .handler = handler_clock_put},
    {.uri = "/api/supply/clock/sync", .method = HTTP_POST, .handler = handler_clock_sync},
    {.uri = "/api/limits", .method = HTTP_GET, .handler = handler_limits_get},
    {.uri = "/api/limits", .method = HTTP_PUT, .handler = handler_limits_put},
    {.uri = "/api/history", .method = HTTP_GET, .handler = handler_history},
    {.uri = "/api/sim", .method = HTTP_POST, .handler = handler_sim},
};
_Static_assert(sizeof(API_PSU_ROUTES) / sizeof(API_PSU_ROUTES[0]) == API_PSU_ROUTE_COUNT,
               "update API_PSU_ROUTE_COUNT in api.h");
