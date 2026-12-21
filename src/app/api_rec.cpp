// Recording part of the REST API (docs/spec/api.md "Recording"). The recordings are recorder.h.
//
// The httpd task never waits on the flash or on the recorder (STOP over REST and the WebSocket
// must stay served):
//  - GET /api/recordings and GET /api/recordings/<id> read a snapshot under a short lock;
//  - start, stop, rename, delete and markers go to a control worker, which waits for the recorder
//    task (it does every flash write of the recordings) and answers;
//  - the answers that read many files go to two download workers: "rec_dl" for the CSV and the raw
//    parts, "rec_js" for the chart data, the markers and the long history, so a large CSV never
//    holds a chart. They read the flash, so their stacks are in internal RAM (the cache is off
//    during flash operations); the control worker never touches the flash (PSRAM stack).
// Each worker gets the request through httpd_req_async_handler_begin, with a token that tells it
// when the client went away (http_util.h), checked before every send.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "http_util.h"
#include "mem.h"
#include "psu_service.h"
#include "recorder.h"

namespace {

const char *TAG = "api_rec";
constexpr size_t kErrLen = 200;
// A download that does not move: closed after kSlowAfterMs below kMinRate bytes per second, and
// after kDeadlineMs in all, so one stalled client cannot hold a worker.
constexpr int64_t kSlowAfterMs = 15000;
constexpr int64_t kMinRate = 512;
constexpr int64_t kDeadlineMs = 15 * 60 * 1000;
// rec_dl: the CSV of a part (CsvPartRows and RecReader in PSRAM), LittleFS's read path, cJSON for
// none. rec_js: the chart data and the long history (arrays in PSRAM), cJSON per marker. Both log
// their high-water mark after the first job.
constexpr uint32_t kDlStack = 6144;
constexpr uint32_t kJsStack = 5120;
constexpr uint32_t kCtlStack = 6144; // PSRAM: cJSON and the waits, no flash

esp_err_t send_status(httpd_req_t *req, int status, cJSON *out, const char *err) {
    if (out != nullptr) {
        return http_send_cjson(req, status, out);
    }
    return http_send_error(req, status, err);
}

// "/api/recordings/<id>[/<rest>]": the id and what follows (without '/' and the query).
bool split_path(httpd_req_t *req, char *id, size_t id_len, char *rest, size_t rest_len) {
    const char *p = req->uri + strlen("/api/recordings/");
    const size_t n = strcspn(p, "/?");
    if (n == 0 || n >= id_len) {
        return false;
    }
    memcpy(id, p, n);
    id[n] = '\0';
    rest[0] = '\0';
    if (p[n] == '/') {
        const char *r = p + n + 1;
        const size_t m = strcspn(r, "?");
        if (m >= rest_len) {
            return false;
        }
        memcpy(rest, r, m);
        rest[m] = '\0';
    }
    return true;
}

// ---- jobs ---------------------------------------------------------------------------------------------------

enum class Job : uint8_t { data, csv, markers, part, long_history, start, stop, rename, remove, marker };

struct RecJob {
    httpd_req_t *req = nullptr; // the async copy
    http_async_token_t *token = nullptr;
    int fd = -1;
    Job kind = Job::data;
    char id[12] = "";
    int part = 0;
    char query[512] = "";
    cJSON *body = nullptr; // control jobs
};

QueueHandle_t g_dl = nullptr, g_js = nullptr, g_ctl = nullptr;

struct Sender {
    RecJob *job;
    bool started = false;
    bool failed = false;
    const char *type = "application/json";
    char disposition[140] = "";
    int64_t t0_us = 0;
    int64_t bytes = 0;
};

int chunk(void *ctx, const char *data, size_t len) {
    Sender &s = *static_cast<Sender *>(ctx);
    if (s.failed || http_async_token_cancelled(s.job->token)) {
        s.failed = true;
        return -1; // the client is gone: never send on a socket that may be another client's
    }
    const int64_t ms = (esp_timer_get_time() - s.t0_us) / 1000;
    if (ms > kDeadlineMs || (ms > kSlowAfterMs && s.bytes * 1000 < kMinRate * ms)) {
        s.failed = true;
        return -1;
    }
    if (!s.started) {
        s.started = true;
        httpd_resp_set_type(s.job->req, s.type);
        httpd_resp_set_hdr(s.job->req, "Cache-Control", "no-store");
        if (s.disposition[0] != '\0') {
            httpd_resp_set_hdr(s.job->req, "Content-Disposition", s.disposition);
        }
    }
    if (httpd_resp_send_chunk(s.job->req, data, static_cast<ssize_t>(len)) != ESP_OK) {
        s.failed = true;
        return -1;
    }
    s.bytes += static_cast<int64_t>(len);
    return 0;
}

void attachment(void *ctx, const char *filename) {
    Sender &s = *static_cast<Sender *>(ctx);
    snprintf(s.disposition, sizeof(s.disposition), "attachment; filename=\"%s\"", filename);
}

void run_download(RecJob &j) {
    Sender s{&j};
    s.t0_us = esp_timer_get_time();
    char err[kErrLen] = "";
    int st = 500;
    switch (j.kind) {
        case Job::data: st = recorder_data_query(j.id, j.query, chunk, &s, err, sizeof(err)); break;
        case Job::csv:
            s.type = "text/csv; charset=utf-8";
            st = recorder_csv(j.id, j.query, attachment, chunk, &s, err, sizeof(err));
            break;
        case Job::markers: st = recorder_markers(j.id, chunk, &s, err, sizeof(err)); break;
        case Job::part:
            s.type = "application/octet-stream";
            st = recorder_part(j.id, j.part, attachment, chunk, &s, err, sizeof(err));
            break;
        case Job::long_history: st = recorder_long_history(j.query, chunk, &s, err, sizeof(err)); break;
        default: break;
    }
    if (http_async_token_cancelled(j.token)) {
        return;
    }
    if (!s.started) {
        http_send_error(j.req, st > 0 ? st : 500, err[0] ? err : "The answer could not be built.");
        return;
    }
    if (st != 200 || s.failed) {
        // Streaming had started: close the connection, so a cut-off file never looks complete.
        httpd_sess_trigger_close(j.req->handle, j.fd);
        return;
    }
    httpd_resp_send_chunk(j.req, nullptr, 0);
}

void run_control(RecJob &j) {
    char err[kErrLen] = "";
    cJSON *out = nullptr;
    int st = 500;
    switch (j.kind) {
        case Job::start: st = recorder_start_manual(j.body, &out, err, sizeof(err)); break;
        case Job::stop:
            out = recorder_stop_manual();
            st = 200;
            break;
        case Job::rename: st = recorder_rename(j.id, j.body, &out, err, sizeof(err)); break;
        case Job::remove: st = recorder_delete(j.id, err, sizeof(err)); break;
        case Job::marker: st = recorder_add_marker(j.id, j.body, err, sizeof(err)); break;
        default: break;
    }
    if (http_async_token_cancelled(j.token)) {
        cJSON_Delete(out);
        return;
    }
    if (st == 200 && out == nullptr) {
        http_send_ok(j.req);
    } else {
        send_status(j.req, st, out, err);
    }
}

void finish(RecJob *j) {
    cJSON_Delete(j->body);
    http_async_finish(j->req, j->token);
    j->~RecJob();
    free(j);
}

void worker(void *arg) {
    QueueHandle_t q = static_cast<QueueHandle_t>(arg);
    bool logged = false;
    for (;;) {
        RecJob *j = nullptr;
        if (xQueueReceive(q, &j, portMAX_DELAY) != pdTRUE || j == nullptr) {
            continue;
        }
        if (!http_async_token_cancelled(j->token)) { // a client that left while it waited: skipped
            if (q == g_ctl) {
                run_control(*j);
            } else {
                run_download(*j);
            }
        }
        if (!logged) {
            logged = true;
            ESP_LOGI(TAG, "%s stack: %u bytes never used after the first job", pcTaskGetName(nullptr),
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
        }
        finish(j);
    }
}

esp_err_t queue_job(httpd_req_t *req, QueueHandle_t q, Job kind, const char *id, int part, cJSON *body) {
    RecJob *j = static_cast<RecJob *>(mem_alloc_ext(sizeof(RecJob)));
    if (j == nullptr || q == nullptr) {
        free(j);
        cJSON_Delete(body);
        return http_send_error(req, 503, q == nullptr ? "Recording is not available: its workers did not start."
                                                      : "The controller is busy. Try again in a moment.");
    }
    new (j) RecJob();
    j->kind = kind;
    j->part = part;
    j->body = body;
    snprintf(j->id, sizeof(j->id), "%s", id != nullptr ? id : "");
    const char *qs = strchr(req->uri, '?');
    if (qs != nullptr && strlen(qs + 1) >= sizeof(j->query)) {
        cJSON_Delete(body);
        free(j);
        return http_send_error(req, 422, "The query is too long.");
    }
    snprintf(j->query, sizeof(j->query), "%s", qs != nullptr ? qs + 1 : "");
    j->fd = httpd_req_to_sockfd(req);
    j->token = http_async_token_new(req);
    if (httpd_req_async_handler_begin(req, &j->req) != ESP_OK) {
        http_async_token_release(j->token);
        cJSON_Delete(body);
        free(j);
        return http_send_error(req, 503, "The controller is busy. Try again in a moment.");
    }
    if (xQueueSend(q, &j, 0) != pdTRUE) {
        http_send_error(j->req, 503, "The recorder is busy with other requests. Try again in a moment.");
        finish(j);
    }
    return ESP_OK;
}

// ---- handlers -----------------------------------------------------------------------------------------------

esp_err_t handler_list(httpd_req_t *req) {
    char err[kErrLen] = "";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const int st = recorder_list(http_chunk_writer, req, err, sizeof(err));
    if (st == 503) {
        return http_send_error(req, 503, err);
    }
    if (st != 200) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t handler_start(httpd_req_t *req) {
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    return queue_job(req, g_ctl, Job::start, nullptr, 0, body);
}

// Always accepted. No body.
esp_err_t handler_stop(httpd_req_t *req) {
    return queue_job(req, g_ctl, Job::stop, nullptr, 0, nullptr);
}

esp_err_t handler_get(httpd_req_t *req) {
    char id[12], rest[24];
    if (!split_path(req, id, sizeof(id), rest, sizeof(rest))) {
        return http_send_error(req, 404, "There is no recording with this id.");
    }
    if (rest[0] == '\0') {
        cJSON *out = nullptr;
        char err[kErrLen] = "";
        const int st = recorder_get(id, &out, err, sizeof(err));
        return send_status(req, st, out, err);
    }
    if (strcmp(rest, "data") == 0) {
        return queue_job(req, g_js, Job::data, id, 0, nullptr);
    }
    if (strcmp(rest, "csv") == 0) {
        return queue_job(req, g_dl, Job::csv, id, 0, nullptr);
    }
    if (strcmp(rest, "markers") == 0) {
        return queue_job(req, g_js, Job::markers, id, 0, nullptr);
    }
    if (strncmp(rest, "parts/", 6) == 0) {
        char *end = nullptr;
        const long k = strtol(rest + 6, &end, 10);
        if (end != rest + 6 && strcmp(end, ".rec") == 0 && k >= 1 && k <= 16) {
            return queue_job(req, g_dl, Job::part, id, static_cast<int>(k), nullptr);
        }
    }
    return http_send_error(req, 404, "There is no such API endpoint.");
}

esp_err_t handler_patch(httpd_req_t *req) {
    char id[12], rest[24];
    if (!split_path(req, id, sizeof(id), rest, sizeof(rest)) || rest[0] != '\0') {
        return http_send_error(req, 404, "There is no recording with this id.");
    }
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL;
    }
    return queue_job(req, g_ctl, Job::rename, id, 0, body);
}

esp_err_t handler_post(httpd_req_t *req) {
    char id[12], rest[24];
    if (!split_path(req, id, sizeof(id), rest, sizeof(rest)) || strcmp(rest, "markers") != 0) {
        return http_send_error(req, 404, "There is no such API endpoint.");
    }
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL;
    }
    return queue_job(req, g_ctl, Job::marker, id, 0, body);
}

esp_err_t handler_delete(httpd_req_t *req) {
    char id[12], rest[24];
    if (!split_path(req, id, sizeof(id), rest, sizeof(rest)) || rest[0] != '\0') {
        return http_send_error(req, 404, "There is no recording with this id.");
    }
    return queue_job(req, g_ctl, Job::remove, id, 0, nullptr);
}

esp_err_t handler_long(httpd_req_t *req) {
    return queue_job(req, g_js, Job::long_history, nullptr, 0, nullptr);
}

bool make_worker(QueueHandle_t &q, const char *name, uint32_t stack, bool psram) {
    q = xQueueCreate(4, sizeof(RecJob *));
    if (q == nullptr) {
        return false;
    }
    const BaseType_t ok = psram ? xTaskCreateWithCaps(worker, name, stack, q, 4, nullptr, MALLOC_CAP_SPIRAM)
                                : xTaskCreate(worker, name, stack, q, 4, nullptr);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "%s could not start", name);
        vQueueDelete(q);
        q = nullptr;
        return false;
    }
    return true;
}

} // namespace

extern "C" bool api_rec_start(void) {
    // At boot, not at the first request: the internal-RAM stacks are taken while the heap is whole.
    const bool a = make_worker(g_dl, "rec_dl", kDlStack, false);
    const bool b = make_worker(g_js, "rec_js", kJsStack, false);
    const bool c = make_worker(g_ctl, "rec_ctl", kCtlStack, true);
    return a && b && c;
}

// Every field named: C++ warns about members left out of a designated initializer.
#define ROUTE(u, m, h)                                                                                       \
    {                                                                                                      \
        .uri = (u), .method = (m), .handler = (h), .user_ctx = nullptr, .is_websocket = false,             \
        .handle_ws_control_frames = false, .supported_subprotocol = nullptr                                \
    }

extern "C" {

const httpd_uri_t API_REC_ROUTES[] = {
    ROUTE("/api/recordings", HTTP_GET, handler_list),
    ROUTE("/api/recordings/start", HTTP_POST, handler_start),
    ROUTE("/api/recordings/stop", HTTP_POST, handler_stop),
    ROUTE("/api/recordings/*", HTTP_GET, handler_get),
    ROUTE("/api/recordings/*", HTTP_PATCH, handler_patch),
    ROUTE("/api/recordings/*", HTTP_POST, handler_post),
    ROUTE("/api/recordings/*", HTTP_DELETE, handler_delete),
    ROUTE("/api/history/long", HTTP_GET, handler_long),
};
static_assert(sizeof(API_REC_ROUTES) / sizeof(API_REC_ROUTES[0]) == API_REC_ROUTE_COUNT,
              "update API_REC_ROUTE_COUNT in api.h");

} // extern "C"
