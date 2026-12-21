// MQTT and notifications part of the REST API (docs/spec/api.md "MQTT" and "Notifications"):
// GET /api/mqtt, GET /api/notify (anyone) and PUT /api/mqtt, PUT /api/notify, POST /api/notify/test
// (admin). The services themselves are mqtt_service.cpp and notifier.cpp.

#include "admin.h"
#include "api.h"
#include "http_util.h"
#include "mqtt_service.h"
#include "notifier.h"

namespace {

esp_err_t answer(httpd_req_t *req, const char *key, cJSON *inner) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr || inner == nullptr) {
        cJSON_Delete(o);
        cJSON_Delete(inner);
        return http_send_error(req, 500, "Out of memory.");
    }
    cJSON_AddItemToObject(o, key, inner);
    return http_send_cjson(req, 200, o);
}

esp_err_t mqtt_get(httpd_req_t *req) {
    return answer(req, "mqtt", mqtt_json());
}

// MQTT can switch the output (commands) and sends everything to a broker: admin only.
esp_err_t mqtt_put_handler(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    // The broker's CA certificate (up to 6 KB of PEM) makes this body larger than most.
    cJSON *body = http_read_json(req, 8192);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char err[200] = "";
    const int status = mqtt_put(body, err, sizeof(err));
    cJSON_Delete(body);
    if (status != 200) {
        return http_send_error(req, status, err);
    }
    return answer(req, "mqtt", mqtt_json());
}

// The ntfy topic and the webhook address are shown with admin only (they work like passwords).
esp_err_t notify_get(httpd_req_t *req) {
    return answer(req, "notify", notifier_json(admin_check(req)));
}

esp_err_t notify_put_handler(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL;
    }
    char err[200] = "";
    const int status = notifier_put(body, err, sizeof(err));
    cJSON_Delete(body);
    if (status != 200) {
        return http_send_error(req, status, err);
    }
    return answer(req, "notify", notifier_json(true));
}

// A test message costs a message on the owner's phone: admin, like the settings.
esp_err_t notify_test_handler(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    char err[200] = "";
    const int status = notifier_test(err, sizeof(err));
    if (status != 200) {
        return http_send_error(req, status, err);
    }
    return answer(req, "notify", notifier_json(true));
}

} // namespace

#define ROUTE(u, m, h)                                                                                       \
    {                                                                                                      \
        .uri = (u), .method = (m), .handler = (h), .user_ctx = nullptr, .is_websocket = false,             \
        .handle_ws_control_frames = false, .supported_subprotocol = nullptr                                \
    }

const httpd_uri_t API_MQTT_ROUTES[] = {
    ROUTE("/api/mqtt", HTTP_GET, mqtt_get),
    ROUTE("/api/mqtt", HTTP_PUT, mqtt_put_handler),
    ROUTE("/api/notify", HTTP_GET, notify_get),
    ROUTE("/api/notify", HTTP_PUT, notify_put_handler),
    ROUTE("/api/notify/test", HTTP_POST, notify_test_handler),
};
static_assert(sizeof(API_MQTT_ROUTES) / sizeof(API_MQTT_ROUTES[0]) == API_MQTT_ROUTE_COUNT,
              "update API_MQTT_ROUTE_COUNT in api.h");
