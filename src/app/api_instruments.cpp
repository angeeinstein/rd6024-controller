// Instrument interfaces part of the REST API (docs/spec/api.md "Instrument interfaces"):
// GET /api/interfaces (anyone) and PUT /api/interfaces (admin). The interfaces themselves are
// instruments.cpp.

#include "api.h"
#include "http_util.h"
#include "instruments.h"

namespace {

esp_err_t answer(httpd_req_t *req) {
    cJSON *o = cJSON_CreateObject();
    cJSON *i = instruments_json();
    if (o == nullptr || i == nullptr) {
        cJSON_Delete(o);
        cJSON_Delete(i);
        return http_send_error(req, 500, "Out of memory.");
    }
    cJSON_AddItemToObject(o, "interfaces", i);
    return http_send_cjson(req, 200, o);
}

esp_err_t handler_get(httpd_req_t *req) {
    return answer(req);
}

// Switching an interface on opens a port without a login: admin only (instruments.md).
esp_err_t handler_put(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[200] = "";
    const int status = instruments_put(body, err, sizeof(err));
    cJSON_Delete(body);
    if (status != 200) {
        return http_send_error(req, status, err);
    }
    return answer(req);
}

} // namespace

#define ROUTE(u, m, h)                                                                                       \
    {                                                                                                      \
        .uri = (u), .method = (m), .handler = (h), .user_ctx = nullptr, .is_websocket = false,             \
        .handle_ws_control_frames = false, .supported_subprotocol = nullptr                                \
    }

const httpd_uri_t API_INSTRUMENTS_ROUTES[] = {
    ROUTE("/api/interfaces", HTTP_GET, handler_get),
    ROUTE("/api/interfaces", HTTP_PUT, handler_put),
};
static_assert(sizeof(API_INSTRUMENTS_ROUTES) / sizeof(API_INSTRUMENTS_ROUTES[0]) == API_INSTRUMENTS_ROUTE_COUNT,
              "update API_INSTRUMENTS_ROUTE_COUNT in api.h");
