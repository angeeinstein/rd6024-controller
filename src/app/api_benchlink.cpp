// Benchlink part of the REST API (docs/spec/api.md "Benchlink"): GET /api/benchlink (anyone, without
// the key) and PUT /api/benchlink (admin). The connection itself is benchlink_service.cpp.

#include "api.h"
#include "benchlink_service.h"
#include "http_util.h"

namespace {

esp_err_t answer(httpd_req_t *req) {
    cJSON *o = cJSON_CreateObject();
    cJSON *b = benchlink_json();
    if (o == nullptr || b == nullptr) {
        cJSON_Delete(o);
        cJSON_Delete(b);
        return http_send_error(req, 500, "Out of memory.");
    }
    cJSON_AddItemToObject(o, "benchlink", b);
    return http_send_cjson(req, 200, o);
}

esp_err_t handler_get(httpd_req_t *req) { return answer(req); }

// Benchlink can switch the output: admin only.
esp_err_t handler_put(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[200] = "";
    const int status = benchlink_put(body, err, sizeof(err));
    cJSON_Delete(body);
    return status == 200 ? answer(req) : http_send_error(req, status, err);
}

} // namespace

#define ROUTE(u, m, h)                                                                                       \
    {                                                                                                      \
        .uri = (u), .method = (m), .handler = (h), .user_ctx = nullptr, .is_websocket = false,             \
        .handle_ws_control_frames = false, .supported_subprotocol = nullptr                                \
    }

const httpd_uri_t API_BENCHLINK_ROUTES[] = {
    ROUTE("/api/benchlink", HTTP_GET, handler_get),
    ROUTE("/api/benchlink", HTTP_PUT, handler_put),
};
static_assert(sizeof(API_BENCHLINK_ROUTES) / sizeof(API_BENCHLINK_ROUTES[0]) == API_BENCHLINK_ROUTE_COUNT,
              "update API_BENCHLINK_ROUTE_COUNT in api.h");
