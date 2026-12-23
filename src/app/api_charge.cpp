// Battery charging part of the REST API (docs/spec/api.md "Battery charging"): profiles, the
// battery library and the charge session. The library is battery_lib.h, the session psu_charge.h.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

#include "api.h"
#include "api_requests.h"
#include "battery_lib.h"
#include "charge_link.h"
#include "charge_profile.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "fs.h"
#include "http_util.h"
#include "mem.h"
#include "psu_charge.h"
#include "psu_run.h"
#include "psu_service.h"
#include "recorder.h"
#include "timeutil.h"

namespace {

const char *TAG = "api_charge";
constexpr size_t kErrLen = 200;

esp_err_t send_status(httpd_req_t *req, int status, cJSON *out, const char *err) {
    if (out != nullptr) {
        return http_send_cjson(req, status, out);
    }
    return http_send_error(req, status, err);
}

// "/api/batteries/<id>[/sessions]" -> id into out (false when malformed); *sessions = suffix.
bool battery_id_from_path(httpd_req_t *req, char *out, size_t len, bool *sessions) {
    const char *p = req->uri + strlen("/api/batteries/");
    const size_t n = strcspn(p, "/?");
    *sessions = false;
    if (n == 0 || n >= len) {
        return false;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    const char *rest = p + n;
    if (strncmp(rest, "/sessions", 9) == 0 && (rest[9] == '\0' || rest[9] == '?')) {
        *sessions = true;
    } else if (*rest != '\0' && *rest != '?') {
        return false;
    }
    return true;
}

// ---- profiles -----------------------------------------------------------------------------------

// 6 significant digits: 4.2f prints as 4.2, not 4.19999980926514.
double num(float v) {
    char b[32];
    snprintf(b, sizeof(b), "%.6g", static_cast<double>(v));
    return strtod(b, nullptr);
}

void add_f(cJSON *o, const char *key, float v) {
    cJSON_AddNumberToObject(o, key, num(v));
}

void add_opt(cJSON *o, const char *key, const std::optional<float> &v) {
    if (v && std::isfinite(*v)) {
        cJSON_AddNumberToObject(o, key, num(*v));
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

// The profile as in docs/spec/charging.md, every default filled in, plus "builtin": true.
cJSON *profile_json(const rdc::Profile &p) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "format", 1);
    cJSON_AddStringToObject(o, "id", p.id);
    cJSON_AddStringToObject(o, "name", p.name);
    cJSON_AddStringToObject(o, "family", rdc::family_name(p.family));
    cJSON_AddStringToObject(o, "chemistry", p.chemistry);
    cJSON_AddStringToObject(o, "method", rdc::method_name(p.method));
    cJSON_AddStringToObject(o, "notes", p.notes != nullptr ? p.notes : "");
    cJSON *src = cJSON_AddArrayToObject(o, "sources");
    for (size_t k = 0; k < p.source_count && k < p.sources.size(); k++) {
        cJSON_AddItemToArray(src, cJSON_CreateString(p.sources[k] != nullptr ? p.sources[k] : ""));
    }
    cJSON *cell = cJSON_AddObjectToObject(o, "cell");
    add_f(cell, "nominal_v", p.cell.nominal_v);
    add_f(cell, "floor_v", p.cell.floor_v);
    add_f(cell, "full_v", p.cell.full_v);
    add_f(cell, "abort_v", p.cell.abort_v);
    cJSON *cur = cJSON_AddObjectToObject(o, "current");
    add_f(cur, "charge_c", p.current.charge_c);
    add_f(cur, "max_c", p.current.max_c);
    add_opt(cur, "max_a", p.current.max_a);
    cJSON *lim = cJSON_AddObjectToObject(o, "limits");
    add_f(lim, "temp_min_c", p.limits.temp_min_c);
    add_f(lim, "temp_max_c", p.limits.temp_max_c);
    add_opt(lim, "temp_rise_abort_c_per_min", p.limits.temp_rise_abort_c_per_min);
    add_f(lim, "max_time_s", p.limits.max_time_s);
    add_opt(lim, "timer_factor", p.limits.timer_factor);
    add_f(lim, "max_ah_factor", p.limits.max_ah_factor);
    add_f(lim, "coulomb_eff", p.limits.coulomb_eff);
    cJSON *ocv = cJSON_AddArrayToObject(o, "ocv");
    for (size_t k = 0; k < p.ocv.count && k < p.ocv.points.size(); k++) {
        cJSON *pt = cJSON_CreateArray();
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(num(p.ocv.points[k].soc)));
        cJSON_AddItemToArray(pt, cJSON_CreateNumber(num(p.ocv.points[k].v)));
        cJSON_AddItemToArray(ocv, pt);
    }
    switch (p.method) {
        case rdc::ChargeMethod::cccv: {
            cJSON *m = cJSON_AddObjectToObject(o, "cccv");
            add_f(m, "v_cell", p.cccv.v_cell);
            add_f(m, "term_c", p.cccv.term_c);
            if (p.cccv.precharge) {
                cJSON *pc = cJSON_AddObjectToObject(m, "precharge");
                add_f(pc, "below_v", p.cccv.precharge->below_v);
                add_f(pc, "c", p.cccv.precharge->c);
                add_f(pc, "max_s", p.cccv.precharge->max_s);
            } else {
                cJSON_AddNullToObject(m, "precharge");
            }
            add_opt(m, "storage_v", p.cccv.storage_v);
            break;
        }
        case rdc::ChargeMethod::lead: {
            cJSON *m = cJSON_AddObjectToObject(o, "lead");
            add_f(m, "absorption_v", p.lead.absorption_v);
            add_f(m, "absorption_end_c", p.lead.absorption_end_c);
            add_f(m, "absorption_max_s", p.lead.absorption_max_s);
            add_f(m, "float_v", p.lead.float_v);
            add_f(m, "float_c", p.lead.float_c);
            add_f(m, "tc_v_per_c", p.lead.tc_v_per_c);
            add_f(m, "tc_ref_c", p.lead.tc_ref_c);
            add_f(m, "tc_min_c", p.lead.tc_min_c);
            add_f(m, "tc_max_c", p.lead.tc_max_c);
            cJSON_AddBoolToObject(m, "equalize_allowed", p.lead.equalize_allowed);
            if (p.lead.equalize) {
                cJSON *eq = cJSON_AddObjectToObject(m, "equalize");
                add_f(eq, "v_cell", p.lead.equalize->v_cell);
                add_f(eq, "c", p.lead.equalize->c);
                add_f(eq, "max_s", p.lead.equalize->max_s);
            } else {
                cJSON_AddNullToObject(m, "equalize");
            }
            break;
        }
        case rdc::ChargeMethod::nickel: {
            cJSON *m = cJSON_AddObjectToObject(o, "nickel");
            add_f(m, "v_cap", p.nickel.v_cap);
            add_opt(m, "minus_dv_v", p.nickel.minus_dv_v);
            add_f(m, "holdoff_s", p.nickel.holdoff_s);
            add_opt(m, "plateau_v", p.nickel.plateau_v);
            add_f(m, "plateau_s", p.nickel.plateau_s);
            add_opt(m, "dtdt_c_per_min", p.nickel.dtdt_c_per_min);
            if (p.nickel.top_off) {
                cJSON *t = cJSON_AddObjectToObject(m, "top_off");
                add_f(t, "c", p.nickel.top_off->c);
                add_f(t, "time_s", p.nickel.top_off->time_s);
            } else {
                cJSON_AddNullToObject(m, "top_off");
            }
            add_opt(m, "trickle_c", p.nickel.trickle_c);
            add_f(m, "probe_required_above_c", p.nickel.probe_required_above_c);
            break;
        }
        case rdc::ChargeMethod::stages: {
            cJSON *arr = cJSON_AddArrayToObject(o, "stages");
            for (size_t k = 0; k < p.stages.count && k < p.stages.list.size(); k++) {
                const rdc::Stage &st = p.stages.list[k];
                cJSON *x = cJSON_CreateObject();
                cJSON_AddStringToObject(x, "name", st.name);
                cJSON_AddStringToObject(x, "kind", rdc::stage_kind_name(st.kind));
                add_f(x, "v_cell", st.v_cell);
                add_opt(x, "c", st.c);
                add_opt(x, "a", st.a);
                add_opt(x, "end_below_c", st.end_below_c);
                add_opt(x, "end_time_s", st.end_time_s);
                add_opt(x, "end_v", st.end_v);
                cJSON_AddItemToArray(arr, x);
            }
            break;
        }
    }
    cJSON_AddBoolToObject(o, "builtin", true);
    return o;
}

struct ProfileEntry {
    uint8_t family;
    uint16_t index;
};

// The built-in profiles by family name, then id (the built-in index is already in id order).
// nullptr without memory.
std::unique_ptr<ProfileEntry[]> profile_order(rdc::Profile &p) {
    const size_t n = rdc::builtin_profile_count();
    std::unique_ptr<ProfileEntry[]> order(new (std::nothrow) ProfileEntry[n > 0 ? n : 1]);
    if (!order) {
        return order;
    }
    for (size_t k = 0; k < n; k++) {
        rdc::builtin_profile(k, p);
        order[k] = {static_cast<uint8_t>(p.family), static_cast<uint16_t>(k)};
    }
    std::stable_sort(order.get(), order.get() + n, [](const ProfileEntry &a, const ProfileEntry &b) {
        return strcmp(rdc::family_name(static_cast<rdc::ChemFamily>(a.family)),
                      rdc::family_name(static_cast<rdc::ChemFamily>(b.family))) < 0;
    });
    return order;
}

// GET /api/charge/profiles: streamed one profile at a time (the notes and sources are long).
esp_err_t handler_profiles(httpd_req_t *req) {
    const size_t n = rdc::builtin_profile_count();
    ext_ptr<rdc::Profile> p = ext_new<rdc::Profile>();
    std::unique_ptr<ProfileEntry[]> order = p ? profile_order(*p) : nullptr;
    if (!order) {
        return http_send_error(req, 500, "Out of memory.");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_resp_send_chunk(req, "{\"profiles\":[", HTTPD_RESP_USE_STRLEN) != ESP_OK) {
        return ESP_FAIL;
    }
    for (size_t k = 0; k < n; k++) {
        if (!rdc::builtin_profile(order[k].index, *p)) {
            continue;
        }
        cJSON *o = profile_json(*p);
        char *text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (text == nullptr) {
            return ESP_FAIL;
        }
        const bool ok = (k == 0 || httpd_resp_send_chunk(req, ",", 1) == ESP_OK) &&
                        httpd_resp_send_chunk(req, text, HTTPD_RESP_USE_STRLEN) == ESP_OK;
        cJSON_free(text);
        if (!ok) {
            return ESP_FAIL;
        }
    }
    httpd_resp_send_chunk(req, "]}", 2);
    return httpd_resp_send_chunk(req, nullptr, 0);
}

// ---- the battery library ------------------------------------------------------------------------

esp_err_t handler_batteries_get(httpd_req_t *req) {
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = battery_lib_list(&out, err, sizeof(err));
    return send_status(req, st, out, err);
}

esp_err_t handler_batteries_post(httpd_req_t *req) {
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = battery_lib_create(body, &out, err, sizeof(err));
    cJSON_Delete(body);
    return send_status(req, st, out, err);
}

esp_err_t handler_battery_put(httpd_req_t *req) {
    char id[12];
    bool sessions;
    if (!battery_id_from_path(req, id, sizeof(id), &sessions) || sessions) {
        return http_send_error(req, 404, "There is no such API endpoint.");
    }
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = battery_lib_update(id, body, &out, err, sizeof(err));
    cJSON_Delete(body);
    return send_status(req, st, out, err);
}

esp_err_t handler_battery_delete(httpd_req_t *req) {
    char id[12];
    bool sessions;
    if (!battery_id_from_path(req, id, sizeof(id), &sessions) || sessions) {
        return http_send_error(req, 404, "There is no such API endpoint.");
    }
    char err[kErrLen] = "";
    const int st = battery_lib_delete(id, err, sizeof(err));
    return st == 200 ? http_send_ok(req) : http_send_error(req, st, err);
}

esp_err_t handler_battery_sessions(httpd_req_t *req) {
    char id[12];
    bool sessions;
    if (!battery_id_from_path(req, id, sizeof(id), &sessions) || !sessions) {
        return http_send_error(req, 404, "There is no such API endpoint.");
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = battery_lib_sessions(id, &out, err, sizeof(err));
    return send_status(req, st, out, err);
}

// ---- the session ----------------------------------------------------------------------------------

// <charge request> -> ChargeRequest. Returns 200, or the status with the sentence in err.
int parse_charge_request(const cJSON *o, ChargeRequest *r, char *err, size_t len) {
    const cJSON *bid = cJSON_GetObjectItemCaseSensitive(o, "battery_id");
    const cJSON *binline = cJSON_GetObjectItemCaseSensitive(o, "battery");
    BatteryRecord rec;
    if (cJSON_IsString(bid)) {
        if (!battery_lib_ready()) {
            snprintf(err, len, "%s", battery_lib_unavailable_text());
            return 503;
        }
        if (!battery_lib_get(bid->valuestring, &rec)) {
            snprintf(err, len, "There is no battery with this id in the library.");
            return 422;
        }
        snprintf(r->battery_id, sizeof(r->battery_id), "%s", rec.id);
    } else if (cJSON_IsObject(binline) && (bid == nullptr || cJSON_IsNull(bid))) {
        // Without the library (no file system): the battery in the request itself.
        if (!battery_validate(binline, false, &rec, err, len)) {
            return 422;
        }
        r->battery_id[0] = '\0';
    } else {
        snprintf(err, len, "Choose a battery from the library.");
        return 422;
    }
    snprintf(r->battery_name, sizeof(r->battery_name), "%s", rec.name);
    r->battery = rec.to_battery();

    const cJSON *pid = cJSON_GetObjectItemCaseSensitive(o, "profile_id");
    if (pid != nullptr && !cJSON_IsNull(pid)) {
        if (!cJSON_IsString(pid) || !rdc::find_builtin_profile(pid->valuestring, r->profile)) {
            snprintf(err, len, "The chosen charge profile is not one of the built-in profiles.");
            return 422;
        }
    } else if (rec.profile_missing || !rdc::find_builtin_profile(rec.profile_id, r->profile)) {
        snprintf(err, len, "The profile %.31s of this battery is not built in any more. Choose another profile for it.",
                 rec.profile_id);
        return 422;
    }
    rdc::copy_text(r->battery.profile_id, sizeof(r->battery.profile_id), r->profile.id);

    const cJSON *opt = cJSON_GetObjectItemCaseSensitive(o, "options");
    const cJSON *term = cJSON_IsObject(opt) ? cJSON_GetObjectItemCaseSensitive(opt, "terminal") : nullptr;
    if (cJSON_IsString(term) && strcmp(term->valuestring, "battery") == 0) {
        r->options.terminal = rdc::Terminal::battery;
    } else if (cJSON_IsString(term) && strcmp(term->valuestring, "output") == 0) {
        r->options.terminal = rdc::Terminal::output;
    } else {
        snprintf(err, len, "Choose the terminal: the green battery terminal, or the red output terminal for packs "
                           "with a BMS.");
        return 422;
    }
    const cJSON *cur = cJSON_GetObjectItemCaseSensitive(opt, "current_a");
    if (cur != nullptr && !cJSON_IsNull(cur)) {
        if (!cJSON_IsNumber(cur) || !(cur->valuedouble > 0) || cur->valuedouble > 1000) {
            snprintf(err, len, "The charge current must be empty (the profile decides) or above 0 A.");
            return 422;
        }
        r->options.current_a = static_cast<float>(cur->valuedouble);
    }
    const cJSON *fin = cJSON_GetObjectItemCaseSensitive(opt, "finish_by_utc");
    if (fin != nullptr && !cJSON_IsNull(fin)) {
        const std::optional<int64_t> t = cJSON_IsString(fin) ? rdc::parse_utc_iso8601(fin->valuestring) : std::nullopt;
        if (!t || *t <= 0) {
            snprintf(err, len, "The end time must be a date and time such as 2026-12-18T10:00:00Z.");
            return 422;
        }
        if (!time_is_valid()) {
            snprintf(err, len, "The controller's clock is not set, so an end time cannot be used.");
            return 422;
        }
        if (r->options.current_a) {
            snprintf(err, len, "Choose either a charge current or an end time, not both.");
            return 422;
        }
        r->options.finish_by_unix_ms = *t;
    }
    struct Flag {
        const char *key;
        const char *what;
        bool *dst;
    };
    const Flag flags[] = {{"storage", "Storage mode", &r->options.storage},
                          {"equalize", "Equalizing", &r->options.equalize},
                          {"maintain", "Keeping the battery charged afterwards", &r->options.maintain}};
    for (const Flag &f : flags) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(opt, f.key);
        if (v == nullptr || cJSON_IsNull(v)) {
            continue;
        }
        if (!cJSON_IsBool(v)) {
            snprintf(err, len, "%s must be on or off (true or false).", f.what);
            return 422;
        }
        *f.dst = cJSON_IsTrue(v) != 0;
    }
    return 200;
}

// The whole body: the charge and what to record.
int parse_body(const cJSON *body, ChargeRequest *r, RecordRequest *record, char *err, size_t len) {
    const int st = parse_charge_request(body, r, err, len);
    if (st != 200) {
        return st;
    }
    const cJSON *opt = cJSON_GetObjectItemCaseSensitive(body, "options");
    return recorder_parse_request(cJSON_GetObjectItemCaseSensitive(opt, "record"), recorder_charge_default(), record,
                                  err, len);
}

int check_or_start(const ChargeRequest &r, const RecordRequest &record, bool start, cJSON **out, char *err, size_t len) {
    // Read before the start: a later bump is this charge's end (its recording's tail).
    const uint32_t seq = recorder_session_seq(1);
    const uint32_t events_from = recorder_events_mark();
    const int st = psu_charge_check(r, start, out, err, len);
    recorder_annotate(*out, start, st, record, rdc::rec::Source::charge, r.battery_name, seq, events_from);
    return st;
}

// Check and start wait up to 2 s for a fresh reading of the battery. That wait runs here, on a
// worker of its own, not on the (single) httpd task: STOP over REST and the WebSocket stays served
// meanwhile. The request is handed over with httpd_req_async_handler_begin (the body is read).
struct ChargeJob {
    httpd_req_t *req = nullptr; // the async copy
    ChargeRequest *r = nullptr; // PSRAM
    bool start = false;
    http_async_token_t *token = nullptr; // cancelled when the client's connection closed
    RecordRequest record;                // options.record (default on, recording.md)
};

constexpr size_t kJobQueue = 2;
// A start needs 8.4 KB (measured in the built image: the pre-check of the profile is the deepest path).
constexpr uint32_t kWorkerStack = 14336;
QueueHandle_t g_jobs = nullptr;

void finish_job(ChargeJob *j, int status, cJSON *out, const char *err) {
    if (http_async_token_cancelled(j->token)) {
        cJSON_Delete(out); // the client is gone: its socket may belong to another client by now
    } else {
        send_status(j->req, status, out, err);
    }
    http_async_finish(j->req, j->token); // never touches a reused socket slot
    if (j->r != nullptr) {
        j->r->~ChargeRequest();
        free(j->r);
    }
    free(j);
}

void charge_worker(void *arg) {
    (void)arg;
    for (;;) {
        ChargeJob *j = nullptr;
        if (xQueueReceive(g_jobs, &j, portMAX_DELAY) != pdTRUE || j == nullptr) {
            continue;
        }
        char err[kErrLen] = "";
        cJSON *out = nullptr;
        const int st = check_or_start(*j->r, j->record, j->start, &out, err, sizeof(err));
        finish_job(j, st, out, err);
    }
}

bool worker_ready() {
    if (g_jobs != nullptr) {
        return true;
    }
    g_jobs = xQueueCreate(kJobQueue, sizeof(ChargeJob *));
    if (g_jobs == nullptr) {
        return false;
    }
    // Never writes flash (NVS saves go to the charge store's worker): the stack can be in PSRAM.
    if (xTaskCreateWithCaps(charge_worker, "chg_req", kWorkerStack, nullptr, 5, nullptr, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(charge_worker, "chg_req", kWorkerStack, nullptr, 5, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "charge request worker could not start");
        vQueueDelete(g_jobs);
        g_jobs = nullptr;
        return false;
    }
    return true;
}

esp_err_t charge_check_or_start(httpd_req_t *req, bool start) {
    const uint32_t generation = psu_run_generation();
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    // ChargeRequest holds a whole Profile (~1 KB): in PSRAM.
    ext_ptr<ChargeRequest> r = ext_new<ChargeRequest>();
    if (!r) {
        cJSON_Delete(body);
        return http_send_error(req, 500, "Out of memory.");
    }
    r->generation = generation;
    char err[kErrLen] = "";
    RecordRequest record;
    const int st = parse_body(body, r.get(), &record, err, sizeof(err));
    cJSON_Delete(body);
    if (st != 200) {
        return http_send_error(req, st, err);
    }
    ChargeJob *j = static_cast<ChargeJob *>(mem_alloc_ext(sizeof(ChargeJob)));
    if (j == nullptr || !worker_ready()) {
        free(j);
        return http_send_error(req, 503, "The controller is busy. Try again in a moment.");
    }
    new (j) ChargeJob();
    j->start = start;
    j->record = record;
    j->token = http_async_token_new(req);
    if (httpd_req_async_handler_begin(req, &j->req) != ESP_OK) {
        http_async_token_release(j->token);
        free(j);
        return http_send_error(req, 503, "The controller is busy. Try again in a moment.");
    }
    j->r = r.release();
    if (xQueueSend(g_jobs, &j, 0) != pdTRUE) {
        finish_job(j, 503, nullptr, "Another battery check is running. Try again in a moment.");
    }
    return ESP_OK;
}

esp_err_t handler_charge_get(httpd_req_t *req) {
    return http_send_cjson(req, 200, psu_charge_get());
}

esp_err_t handler_charge_check(httpd_req_t *req) {
    return charge_check_or_start(req, false);
}

esp_err_t handler_charge_start(httpd_req_t *req) {
    return charge_check_or_start(req, true);
}

// Always accepted, like STOP (but the STOP latch is not set). No body.
esp_err_t handler_charge_stop(httpd_req_t *req) {
    return http_send_cjson(req, 200, psu_charge_stop(PSU_SRC_WEB));
}

} // namespace

int charge_request(const cJSON *body, uint32_t generation, bool start, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    ext_ptr<ChargeRequest> r = ext_new<ChargeRequest>();
    if (!r) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    RecordRequest record;
    r->generation = generation;
    const int st = parse_body(body, r.get(), &record, err, err_len);
    return st == 200 ? check_or_start(*r, record, start, out, err, err_len) : st;
}

int charge_profiles_brief(cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    ext_ptr<rdc::Profile> p = ext_new<rdc::Profile>();
    std::unique_ptr<ProfileEntry[]> order = p ? profile_order(*p) : nullptr;
    if (!order) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(o, "profiles");
    for (size_t k = 0; k < rdc::builtin_profile_count(); k++) {
        if (!rdc::builtin_profile(order[k].index, *p)) {
            continue;
        }
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "profile_id", p->id);
        cJSON_AddStringToObject(x, "name", p->name);
        cJSON_AddStringToObject(x, "family", rdc::family_name(p->family));
        cJSON_AddStringToObject(x, "chemistry", p->chemistry);
        cJSON_AddStringToObject(x, "method", rdc::method_name(p->method));
        add_f(x, "nominal_v_per_cell", p->cell.nominal_v);
        add_f(x, "empty_v_per_cell", p->cell.floor_v);
        add_f(x, "full_v_per_cell", p->cell.full_v);
        add_f(x, "charge_c", p->current.charge_c);
        cJSON_AddItemToArray(list, x);
    }
    *out = o;
    return 200;
}

// Every field named: C++ warns about members left out of a designated initializer.
#define ROUTE(u, m, h)                                                                                       \
    {                                                                                                      \
        .uri = (u), .method = (m), .handler = (h), .user_ctx = nullptr, .is_websocket = false,             \
        .handle_ws_control_frames = false, .supported_subprotocol = nullptr                                \
    }

extern "C" {

const httpd_uri_t API_CHARGE_ROUTES[] = {
    ROUTE("/api/charge", HTTP_GET, handler_charge_get),
    ROUTE("/api/charge/profiles", HTTP_GET, handler_profiles),
    ROUTE("/api/charge/check", HTTP_POST, handler_charge_check),
    ROUTE("/api/charge/start", HTTP_POST, handler_charge_start),
    ROUTE("/api/charge/stop", HTTP_POST, handler_charge_stop),
    ROUTE("/api/batteries", HTTP_GET, handler_batteries_get),
    ROUTE("/api/batteries", HTTP_POST, handler_batteries_post),
    ROUTE("/api/batteries/*", HTTP_PUT, handler_battery_put),
    ROUTE("/api/batteries/*", HTTP_DELETE, handler_battery_delete),
    ROUTE("/api/batteries/*", HTTP_GET, handler_battery_sessions),
};
static_assert(sizeof(API_CHARGE_ROUTES) / sizeof(API_CHARGE_ROUTES[0]) == API_CHARGE_ROUTE_COUNT,
              "update API_CHARGE_ROUTE_COUNT in api.h");

} // extern "C"
