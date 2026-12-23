// Automation part of the REST API (docs/spec/api.md "Automation: programs, constant power,
// auto-off"): the programs library (program_lib.h), a run (psu_run.h) and its results, and the
// auto-off watcher.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>
#include <optional>

#include "api.h"
#include "api_requests.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "http_util.h"
#include "mem.h"
#include "program.h"
#include "program_lib.h"
#include "psu_run.h"
#include "psu_service.h"
#include "recorder.h"
#include "regulator.h"
#include "timeutil.h"

namespace {

const char *TAG = "api_run";
constexpr size_t kErrLen = 200;

esp_err_t send_status(httpd_req_t *req, int status, cJSON *out, const char *err) {
    if (out != nullptr) {
        return http_send_cjson(req, status, out);
    }
    return http_send_error(req, status, err);
}

// "/api/programs/<id>" -> the id, URL-decoded (false when malformed).
bool program_id_from_path(httpd_req_t *req, char *out, size_t len) {
    const char *p = req->uri + strlen("/api/programs/");
    const size_t n = strcspn(p, "?");
    if (n == 0 || n >= len) {
        return false;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    http_url_decode(out);
    return out[0] != '\0' && strchr(out, '/') == nullptr;
}

// ---- the programs library ---------------------------------------------------------------------------

esp_err_t handler_programs_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (program_lib_list(http_chunk_writer, req) != 0) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t handler_programs_post(httpd_req_t *req) {
    char *body = http_read_body(req, kProgramBodyMaxBytes);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = program_lib_create(body, strlen(body), &out, err, sizeof(err));
    free(body);
    return send_status(req, st, out, err);
}

esp_err_t handler_program_get(httpd_req_t *req) {
    char id[kProgramIdSize];
    if (!program_id_from_path(req, id, sizeof(id))) {
        return http_send_error(req, 404, "There is no program with this id.");
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = program_lib_get(id, &out, err, sizeof(err));
    return send_status(req, st, out, err);
}

esp_err_t handler_program_put(httpd_req_t *req) {
    char id[kProgramIdSize];
    if (!program_id_from_path(req, id, sizeof(id))) {
        return http_send_error(req, 404, "There is no program with this id.");
    }
    char *body = http_read_body(req, kProgramBodyMaxBytes);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = program_lib_update(id, body, strlen(body), &out, err, sizeof(err));
    free(body);
    return send_status(req, st, out, err);
}

esp_err_t handler_program_delete(httpd_req_t *req) {
    char id[kProgramIdSize];
    if (!program_id_from_path(req, id, sizeof(id))) {
        return http_send_error(req, 404, "There is no program with this id.");
    }
    char err[kErrLen] = "";
    const int st = program_lib_delete(id, err, sizeof(err));
    return st == 200 ? http_send_ok(req) : http_send_error(req, st, err);
}

// ---- a <run request> ----------------------------------------------------------------------------------

// Fields of a builder or of "power": only the known ones (unknown ones are usually typos).
bool only_keys(const cJSON *o, const char *what, const char *const *keys, size_t n, char *err, size_t len) {
    for (const cJSON *it = o->child; it != nullptr; it = it->next) {
        bool known = false;
        for (size_t k = 0; k < n; k++) {
            known = known || strcmp(it->string, keys[k]) == 0;
        }
        if (!known) {
            snprintf(err, len, "%s does not know the field \"%.40s\".", what, it->string);
            return false;
        }
    }
    return true;
}

// A number: required (missing or null refused) or optional (out unchanged).
bool field_number(const cJSON *o, const char *key, const char *what, bool required, std::optional<double> &out,
                  char *err, size_t len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (v == nullptr || cJSON_IsNull(v)) {
        if (required) {
            snprintf(err, len, "%s is missing.", what);
            return false;
        }
        return true;
    }
    if (!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble)) {
        snprintf(err, len, "%s must be a number.", what);
        return false;
    }
    out = v->valuedouble;
    return true;
}

bool field_bool(const cJSON *o, const char *key, const char *what, bool &out, char *err, size_t len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (v == nullptr || cJSON_IsNull(v)) {
        return true;
    }
    if (!cJSON_IsBool(v)) {
        snprintf(err, len, "%s must be on or off (true or false).", what);
        return false;
    }
    out = cJSON_IsTrue(v) != 0;
    return true;
}

bool field_name(const cJSON *o, char *out, size_t size, char *err, size_t len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "name");
    if (v == nullptr || cJSON_IsNull(v)) {
        return true;
    }
    if (!cJSON_IsString(v) || strlen(v->valuestring) >= size) {
        snprintf(err, len, "The name must be text of at most %u bytes.", static_cast<unsigned>(size - 1));
        return false;
    }
    snprintf(out, size, "%s", v->valuestring);
    return true;
}

int64_t to_ms(double s) {
    return std::fabs(s) < 1e12 ? static_cast<int64_t>(std::llround(s * 1000.0)) : -1;
}

void one_problem(RunRequest *r, const char *text) {
    r->problems.count = 1;
    snprintf(r->problems.list[0].text, sizeof(r->problems.list[0].text), "%s", text);
}

int parse_builder(const cJSON *b, RunRequest *r, char *err, size_t len) {
    if (!cJSON_IsObject(b)) {
        snprintf(err, len, "The builder must be an object with its kind and fields.");
        return 422;
    }
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(b, "kind");
    const char *k = cJSON_IsString(kind) ? kind->valuestring : "";
    char why[160] = "";
    bool built = false;
    if (strcmp(k, "soft_start") == 0 || strcmp(k, "timed_output") == 0) {
        const bool soft = k[0] == 's';
        const char *const keys[] = {"kind", "v", "i", soft ? "ramp_s" : "on_s"};
        std::optional<double> v, i, t;
        if (!only_keys(b, soft ? "The soft start" : "The timed output", keys, 4, err, len) ||
            !field_number(b, "v", "The voltage", true, v, err, len) ||
            !field_number(b, "i", "The current limit", true, i, err, len) ||
            !field_number(b, soft ? "ramp_s" : "on_s", soft ? "The ramp time" : "The time on", true, t, err, len)) {
            return 422;
        }
        built = soft ? rdc::build_soft_start(static_cast<float>(*v), static_cast<float>(*i), to_ms(*t), r->program, why,
                                             sizeof(why))
                     : rdc::build_timed_output(static_cast<float>(*v), static_cast<float>(*i), to_ms(*t), r->program,
                                               why, sizeof(why));
    } else if (strcmp(k, "sweep") == 0) {
        const char *const keys[] = {"kind",         "of",           "from",         "to",
                                    "step",         "limit",        "settle_s",     "samples",
                                    "stop_at_compliance", "compliance_for_s", "stop_i_above", "stop_v_above",
                                    "stop_p_above", "name"};
        if (!only_keys(b, "The sweep", keys, sizeof(keys) / sizeof(keys[0]), err, len)) {
            return 422;
        }
        rdc::SweepSpec sw;
        const cJSON *of = cJSON_GetObjectItemCaseSensitive(b, "of");
        if (of != nullptr && !cJSON_IsNull(of)) {
            if (cJSON_IsString(of) && strcmp(of->valuestring, "v") == 0) {
                sw.of_i = false;
            } else if (cJSON_IsString(of) && strcmp(of->valuestring, "i") == 0) {
                sw.of_i = true;
            } else {
                snprintf(err, len, "A sweep is of the voltage (\"v\") or of the current (\"i\").");
                return 422;
            }
        }
        std::optional<double> from, to, step, limit, settle, samples, cfor, si, sv, spw;
        if (!field_number(b, "from", "The start of the sweep", true, from, err, len) ||
            !field_number(b, "to", "The end of the sweep", true, to, err, len) ||
            !field_number(b, "step", "The step of the sweep", true, step, err, len) ||
            !field_number(b, "limit", sw.of_i ? "The voltage limit" : "The current limit", true, limit, err, len) ||
            !field_number(b, "settle_s", "The settling time", false, settle, err, len) ||
            !field_number(b, "samples", "The number of readings per point", false, samples, err, len) ||
            !field_bool(b, "stop_at_compliance", "Stopping at the limit", sw.stop_at_compliance, err, len) ||
            !field_number(b, "compliance_for_s", "The time at the limit", false, cfor, err, len) ||
            !field_number(b, "stop_i_above", "Stop above this current", false, si, err, len) ||
            !field_number(b, "stop_v_above", "Stop above this voltage", false, sv, err, len) ||
            !field_number(b, "stop_p_above", "Stop above this power", false, spw, err, len) ||
            !field_name(b, sw.name, sizeof(sw.name), err, len)) {
            return 422;
        }
        sw.from = static_cast<float>(*from);
        sw.to = static_cast<float>(*to);
        sw.step = static_cast<float>(*step);
        sw.limit = static_cast<float>(*limit);
        if (settle) {
            sw.settle_ms = to_ms(*settle);
        }
        if (samples) {
            if (*samples != std::floor(*samples) || *samples < 1 || *samples > rdc::kMaxSamples) {
                snprintf(err, len, "The number of readings per point must be a whole number from 1 to %u.",
                         static_cast<unsigned>(rdc::kMaxSamples));
                return 422;
            }
            sw.samples = static_cast<uint8_t>(*samples);
        }
        if (cfor) {
            sw.compliance_for_ms = to_ms(*cfor);
        }
        if (si) {
            sw.stop_i_above = static_cast<float>(*si);
        }
        if (sv) {
            sw.stop_v_above = static_cast<float>(*sv);
        }
        if (spw) {
            sw.stop_p_above = static_cast<float>(*spw);
        }
        built = rdc::build_sweep(sw, r->program, why, sizeof(why));
    } else {
        snprintf(err, len, "The builder must be a soft start, a timed output or a sweep.");
        return 422;
    }
    if (!built) {
        one_problem(r, why); // the check says why
    }
    return 200;
}

int parse_power(const cJSON *pw, RunRequest *r, char *err, size_t len) {
    if (!cJSON_IsObject(pw)) {
        snprintf(err, len, "Constant power must be an object with its fields.");
        return 422;
    }
    const char *const keys[] = {"target_w", "adjust",    "v_max",    "i_max", "start",
                                "duration_s", "tolerance", "abort_if", "name"};
    if (!only_keys(pw, "Constant power", keys, sizeof(keys) / sizeof(keys[0]), err, len)) {
        return 422;
    }
    rdc::RegulatorConfig &c = r->regulator;
    const cJSON *adjust = cJSON_GetObjectItemCaseSensitive(pw, "adjust");
    if (adjust != nullptr && !cJSON_IsNull(adjust)) {
        if (cJSON_IsString(adjust) && strcmp(adjust->valuestring, "v") == 0) {
            c.adjust_i = false;
        } else if (cJSON_IsString(adjust) && strcmp(adjust->valuestring, "i") == 0) {
            c.adjust_i = true;
        } else {
            snprintf(err, len, "Constant power adjusts the voltage (\"v\") or the current (\"i\").");
            return 422;
        }
    }
    std::optional<double> target, vmax, imax, start, duration, tol;
    if (!field_number(pw, "target_w", "The target power", true, target, err, len) ||
        !field_number(pw, "v_max", "The highest voltage", true, vmax, err, len) ||
        !field_number(pw, "i_max", "The highest current", true, imax, err, len) ||
        !field_number(pw, "start", "The start value", false, start, err, len) ||
        !field_number(pw, "duration_s", "The duration", false, duration, err, len) ||
        !field_number(pw, "tolerance", "The tolerance", false, tol, err, len) ||
        !field_name(pw, c.name, sizeof(c.name), err, len)) {
        return 422;
    }
    c.target_w = static_cast<float>(*target);
    c.v_max = static_cast<float>(*vmax);
    c.i_max = static_cast<float>(*imax);
    if (start) {
        c.start = static_cast<float>(*start);
    }
    if (duration) {
        c.duration_ms = to_ms(*duration);
    }
    if (tol) {
        c.tolerance = static_cast<float>(*tol);
    }
    const cJSON *abort_if = cJSON_GetObjectItemCaseSensitive(pw, "abort_if");
    if (abort_if != nullptr && !cJSON_IsNull(abort_if)) {
        // The conditions are read by the core, with the same rules and sentences as a program's.
        char *text = cJSON_PrintUnformatted(abort_if);
        if (text == nullptr) {
            snprintf(err, len, "Out of memory.");
            return 500;
        }
        const size_t n = strlen(text);
        const size_t max_tokens = n / 2 + 8 < kProgramMaxTokens ? n / 2 + 8 : kProgramMaxTokens;
        rdc::JsonToken *tok = static_cast<rdc::JsonToken *>(mem_alloc_ext(max_tokens * sizeof(rdc::JsonToken)));
        if (tok == nullptr) {
            cJSON_free(text);
            snprintf(err, len, "Out of memory.");
            return 500;
        }
        r->problems.count = rdc::parse_conditions(text, n, tok, max_tokens, "power.abort_if", c.abort_if,
                                                  r->problems.list, ProgramProblems::kMax);
        free(tok);
        cJSON_free(text);
    }
    r->power = true;
    return 200;
}

// <run request> -> RunRequest. 200 (r->problems may hold what the check reports), or the status
// with the sentence.
int parse_run_request(const cJSON *o, RunRequest *r, bool start, char *err, size_t len) {
    const cJSON *prog = cJSON_GetObjectItemCaseSensitive(o, "program");
    const cJSON *pid = cJSON_GetObjectItemCaseSensitive(o, "program_id");
    const cJSON *builder = cJSON_GetObjectItemCaseSensitive(o, "builder");
    const cJSON *power = cJSON_GetObjectItemCaseSensitive(o, "power");
    const int given = (prog != nullptr) + (pid != nullptr) + (builder != nullptr) + (power != nullptr);
    const char *const keys[] = {"program", "program_id", "revision", "builder", "power", "record"};
    if (!only_keys(o, "A run request", keys, 6, err, len)) {
        return 422;
    }
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(o, "revision");
    std::optional<uint32_t> want;
    if (rev != nullptr && !cJSON_IsNull(rev)) {
        if (pid == nullptr) {
            snprintf(err, len, "A revision goes only with a saved program's id.");
            return 422;
        }
        char *end = nullptr;
        const bool hex = cJSON_IsString(rev) && strlen(rev->valuestring) == 8 &&
                         strspn(rev->valuestring, "0123456789abcdef") == 8;
        const unsigned long v = hex ? strtoul(rev->valuestring, &end, 16) : 0;
        if (!hex || end == nullptr || *end != '\0') {
            snprintf(err, len, "The revision must be 8 hex digits, as the program list gives it.");
            return 422;
        }
        want = static_cast<uint32_t>(v);
    }
    if (given != 1) {
        snprintf(err, len, "Send exactly one of: a program, a saved program's id, a builder, or constant power.");
        return 422;
    }
    if (prog != nullptr) {
        char *text = cJSON_PrintUnformatted(prog);
        if (text == nullptr) {
            snprintf(err, len, "Out of memory.");
            return 500;
        }
        program_parse(text, strlen(text), r->program, r->problems); // the check reports the problems
        cJSON_free(text);
        return 200;
    }
    if (pid != nullptr) {
        if (!cJSON_IsString(pid) || strlen(pid->valuestring) >= sizeof(r->program_id)) {
            snprintf(err, len, "There is no program with this id.");
            return 422;
        }
        snprintf(r->program_id, sizeof(r->program_id), "%s", pid->valuestring);
        const int st = program_lib_load(r->program_id, &r->program, &r->revision, start ? &r->pending : nullptr, err, len);
        if (st == 200) {
            r->have_revision = true;
            // Compared with the revision of the very bytes parsed (program_lib_load); the check
            // endpoint ignores it and reports the current one.
            r->revision_changed = want && *want != r->revision;
        }
        return st;
    }
    if (builder != nullptr) {
        return parse_builder(builder, r, err, len);
    }
    return parse_power(power, r, err, len);
}

// The whole body: the run and what to record (nothing unless asked, recording.md).
int parse_body(const cJSON *body, RunRequest *r, RecordRequest *record, bool start, char *err, size_t len) {
    const int st = parse_run_request(body, r, start, err, len);
    if (st != 200) {
        return st;
    }
    return recorder_parse_request(cJSON_GetObjectItemCaseSensitive(body, "record"), recorder_run_default(), record, err, len);
}

int check_or_start(RunRequest &r, const RecordRequest &record, bool start, cJSON **out, char *err, size_t len) {
    const uint32_t seq = recorder_session_seq(2);
    const uint32_t events_from = recorder_events_mark(); // a later bump is this run's end
    const int st = psu_run_check(r, start, out, err, len);
    const char *src = r.power ? r.regulator.name : r.program.name;
    recorder_annotate(*out, start, st, record, rdc::rec::Source::run, src[0] ? src : "Constant power", seq, events_from);
    return st;
}

// Check and start wait up to 2 s for a fresh reading. That wait runs on a worker of its own, not on
// the (single) httpd task: STOP over REST and the WebSocket stays served meanwhile. The request is
// parsed here first (a saved program is read from the flash on the httpd task, whose stack is in
// internal RAM), then handed over with httpd_req_async_handler_begin.
struct RunJob {
    httpd_req_t *req = nullptr; // the async copy
    RunRequest *r = nullptr;    // PSRAM
    bool start = false;
    http_async_token_t *token = nullptr; // cancelled when the client's connection closed
    RecordRequest record;                // "record" (default off)
};

constexpr size_t kJobQueue = 2;
// psu_run_check: the core's checks (the program walker) and cJSON. Never writes flash (NVS goes to
// the store worker), so the stack can be in PSRAM.
constexpr uint32_t kWorkerStack = 8192;
QueueHandle_t g_jobs = nullptr;

void finish_job(RunJob *j, int status, cJSON *out, const char *err) {
    if (http_async_token_cancelled(j->token)) {
        cJSON_Delete(out); // the client is gone: its socket may belong to another client by now
    } else {
        send_status(j->req, status, out, err);
    }
    http_async_finish(j->req, j->token); // never touches a reused socket slot
    if (j->r != nullptr) {
        j->r->~RunRequest();
        free(j->r);
    }
    free(j);
}

void run_worker(void *arg) {
    (void)arg;
    for (;;) {
        RunJob *j = nullptr;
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
    g_jobs = xQueueCreate(kJobQueue, sizeof(RunJob *));
    if (g_jobs == nullptr) {
        return false;
    }
    if (xTaskCreateWithCaps(run_worker, "run_req", kWorkerStack, nullptr, 5, nullptr, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(run_worker, "run_req", kWorkerStack, nullptr, 5, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "run request worker could not start");
        vQueueDelete(g_jobs);
        g_jobs = nullptr;
        return false;
    }
    return true;
}

esp_err_t run_check_or_start(httpd_req_t *req, bool start) {
    // Read first: a stop (or a changed saved program) from here on cancels this start.
    const uint32_t generation = psu_run_generation();
    // Every draft that Save accepts (48 KB), plus the request's wrapper.
    cJSON *body = http_read_json(req, kProgramBodyMaxBytes + 1024);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    ext_ptr<RunRequest> r = ext_new<RunRequest>(); // a whole Program (~19 KB): PSRAM
    if (!r) {
        cJSON_Delete(body);
        return http_send_error(req, 500, "Out of memory.");
    }
    r->generation = generation;
    char err[kErrLen] = "";
    RecordRequest record;
    const int st = parse_body(body, r.get(), &record, start, err, sizeof(err));
    cJSON_Delete(body);
    if (st != 200) {
        return http_send_error(req, st, err);
    }
    RunJob *j = static_cast<RunJob *>(mem_alloc_ext(sizeof(RunJob)));
    if (j == nullptr || !worker_ready()) {
        free(j);
        return http_send_error(req, 503, "The controller is busy. Try again in a moment.");
    }
    new (j) RunJob();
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
        finish_job(j, 503, nullptr, "Another check is running. Try again in a moment.");
    }
    return ESP_OK;
}

esp_err_t handler_run_get(httpd_req_t *req) {
    return http_send_cjson(req, 200, psu_run_get());
}

esp_err_t handler_run_check(httpd_req_t *req) {
    return run_check_or_start(req, false);
}

esp_err_t handler_run_start(httpd_req_t *req) {
    return run_check_or_start(req, true);
}

// The program the running or last run executes (not the saved file: exactly what runs).
esp_err_t handler_run_program(httpd_req_t *req) {
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = psu_run_program(&out, err, sizeof(err));
    return send_status(req, st, out, err);
}

// Always accepted, like STOP (but the STOP latch is not set). No body.
esp_err_t handler_run_stop(httpd_req_t *req) {
    return http_send_cjson(req, 200, psu_run_stop(PSU_SRC_WEB));
}

// ---- results ------------------------------------------------------------------------------------------

const char *const kColumns[] = {"t_s", "step", "v_set", "i_set", "v", "i", "p", "samples", "cc", "at_stop"};
// The CSV header names the units (a spreadsheet has no other place for them).
const char *kCsvHeader = "t_s,step,v_set_V,i_set_A,v_V,i_A,p_W,samples,cc,at_stop\r\n";

// One row: JSON array (json = true) or CSV line. "." as the decimal point (the C locale).
int format_row(const rdc::ResultRow &r, bool json, char *buf, size_t len) {
    const char *t = r.cc ? "true" : "false";
    const char *a = r.at_stop ? "true" : "false";
    return snprintf(buf, len, json ? "[%.3f,%u,%.3f,%.4f,%.4f,%.4f,%.4f,%u,%s,%s]" : "%.3f,%u,%.3f,%.4f,%.4f,%.4f,%.4f,%u,%s,%s\r\n",
                    static_cast<double>(r.t_ms) / 1000.0, static_cast<unsigned>(r.step) + 1u,
                    static_cast<double>(r.v_set), static_cast<double>(r.i_set), static_cast<double>(r.v),
                    static_cast<double>(r.i), static_cast<double>(r.p), static_cast<unsigned>(r.samples), t, a);
}

// Rows go out in chunks of about 2 KB, not one per row (257 rows would be 257 TCP sends).
class RowBatch {
 public:
    RowBatch(psu_write_fn write, void *ctx) : write_(write), ctx_(ctx) {}
    bool add(const char *data, size_t len) {
        if (len_ + len > sizeof(buf_) && !flush()) {
            return false;
        }
        if (len > sizeof(buf_)) {
            return write_(ctx_, data, len) == 0;
        }
        memcpy(buf_ + len_, data, len);
        len_ += len;
        return true;
    }
    bool flush() {
        if (len_ == 0) {
            return true;
        }
        const bool ok = write_(ctx_, buf_, len_) == 0;
        len_ = 0;
        return ok;
    }

 private:
    psu_write_fn write_;
    void *ctx_;
    char buf_[2048];
    size_t len_ = 0;
};

int load_results(ext_ptr<RunResults> &res, char *err, size_t len) {
    res = ext_new<RunResults>(); // the table is ~10 KB: PSRAM
    if (!res) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    return psu_run_results(res.get(), err, len);
}

int write_results(psu_write_fn write, void *ctx, char *err, size_t err_len) {
    ext_ptr<RunResults> res;
    const int st = load_results(res, err, err_len);
    if (st != 200) {
        return st;
    }
    cJSON *head = cJSON_CreateObject();
    cJSON *cols = cJSON_AddArrayToObject(head, "columns");
    for (const char *c : kColumns) {
        cJSON_AddItemToArray(cols, cJSON_CreateString(c));
    }
    cJSON *run = cJSON_AddObjectToObject(head, "run");
    cJSON_AddNumberToObject(run, "id", static_cast<double>(res->id));
    cJSON_AddStringToObject(run, "name", res->name);
    char iso[32];
    if (res->started_unix_ms > 0 && time_format_iso(res->started_unix_ms, iso, sizeof(iso))) {
        cJSON_AddStringToObject(run, "started_utc", iso);
    } else {
        cJSON_AddNullToObject(run, "started_utc");
    }
    char *text = cJSON_PrintUnformatted(head);
    cJSON_Delete(head);
    if (text == nullptr) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    // {"columns":[...],"run":{...},"rows":[...]}: the head without its closing brace, then the rows.
    const size_t n = strlen(text);
    RowBatch b(write, ctx);
    bool ok = b.add(text, n - 1) && b.add(",\"rows\":[", 9);
    cJSON_free(text);
    for (size_t k = 0; ok && k < res->table.count; k++) {
        if (k > 0) {
            ok = b.add(",", 1);
        }
        char line[200];
        const int len = format_row(res->table.rows[k], true, line, sizeof(line));
        ok = ok && len > 0 && b.add(line, static_cast<size_t>(len));
    }
    return ok && b.add("]}", 2) && b.flush() ? 200 : -1;
}

esp_err_t handler_results(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char err[kErrLen] = "";
    const int st = write_results(http_chunk_writer, req, err, sizeof(err));
    if (st == 200) {
        return httpd_resp_send_chunk(req, nullptr, 0);
    }
    return st < 0 ? ESP_FAIL : http_send_error(req, st, err); // refused before the first byte
}

// "<name>_<YYYY-MM-DD_HHMMSS>.csv" (UTC), or "run_<t_ms>.csv" without a clock. The name keeps
// letters, digits, '-' and '.'; anything else (spaces, quotes, other scripts) becomes '_', so the
// header needs no quoting rules beyond its own quotes.
void csv_filename(const RunResults &r, char *out, size_t len) {
    if (r.started_unix_ms <= 0) {
        snprintf(out, len, "run_%lld.csv", static_cast<long long>(r.started_t_ms));
        return;
    }
    char name[41];
    size_t n = 0;
    for (const char *p = r.name; *p != '\0' && n < sizeof(name) - 1; p++) {
        const char c = *p;
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                          c == '.';
        if (keep) {
            name[n++] = c;
        } else if (n > 0 && name[n - 1] != '_') {
            name[n++] = '_';
        }
    }
    while (n > 0 && (name[n - 1] == '_' || name[n - 1] == '.')) {
        n--;
    }
    name[n] = '\0';
    const time_t t = static_cast<time_t>(r.started_unix_ms / 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(out, len, "%s_%04d-%02d-%02d_%02d%02d%02d.csv", n > 0 ? name : "run", tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

esp_err_t handler_results_csv(httpd_req_t *req) {
    ext_ptr<RunResults> res;
    char err[kErrLen] = "";
    const int st = load_results(res, err, sizeof(err));
    if (st != 200) {
        return http_send_error(req, st, err);
    }
    char file[80], disp[120];
    csv_filename(*res, file, sizeof(file));
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", file);
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Disposition", disp); // the buffer lives until the answer is sent
    RowBatch b(http_chunk_writer, req);
    bool ok = b.add(kCsvHeader, strlen(kCsvHeader));
    for (size_t k = 0; ok && k < res->table.count; k++) {
        char line[200];
        const int len = format_row(res->table.rows[k], false, line, sizeof(line));
        ok = len > 0 && b.add(line, static_cast<size_t>(len));
    }
    if (!ok || !b.flush()) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

// ---- auto-off -----------------------------------------------------------------------------------------

esp_err_t handler_auto_off_get(httpd_req_t *req) {
    return http_send_cjson(req, 200, psu_auto_off_get());
}

esp_err_t handler_auto_off_put(httpd_req_t *req) {
    cJSON *body = http_read_json(req, HTTP_BODY_MAX);
    if (body == nullptr) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    cJSON *out = nullptr;
    char err[kErrLen] = "";
    const int st = psu_auto_off_put(body, &out, err, sizeof(err));
    cJSON_Delete(body);
    return send_status(req, st, out, err);
}

esp_err_t handler_auto_off_delete(httpd_req_t *req) {
    return http_send_cjson(req, 200, psu_auto_off_delete());
}

} // namespace

int run_request(const cJSON *body, uint32_t generation, bool start, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    ext_ptr<RunRequest> r = ext_new<RunRequest>();
    if (!r) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    r->generation = generation;
    RecordRequest record;
    const int st = parse_body(body, r.get(), &record, start, err, err_len);
    return st == 200 ? check_or_start(*r, record, start, out, err, err_len) : st;
}

int run_results_write(psu_write_fn write, void *ctx, char *err, size_t err_len) {
    return write_results(write, ctx, err, err_len);
}

// Every field named: C++ warns about members left out of a designated initializer.
#define ROUTE(u, m, h)                                                                                       \
    {                                                                                                      \
        .uri = (u), .method = (m), .handler = (h), .user_ctx = nullptr, .is_websocket = false,             \
        .handle_ws_control_frames = false, .supported_subprotocol = nullptr                                \
    }

extern "C" {

const httpd_uri_t API_RUN_ROUTES[] = {
    ROUTE("/api/programs", HTTP_GET, handler_programs_get),
    ROUTE("/api/programs", HTTP_POST, handler_programs_post),
    ROUTE("/api/programs/*", HTTP_GET, handler_program_get),
    ROUTE("/api/programs/*", HTTP_PUT, handler_program_put),
    ROUTE("/api/programs/*", HTTP_DELETE, handler_program_delete),
    ROUTE("/api/run", HTTP_GET, handler_run_get),
    ROUTE("/api/run/check", HTTP_POST, handler_run_check),
    ROUTE("/api/run/start", HTTP_POST, handler_run_start),
    ROUTE("/api/run/stop", HTTP_POST, handler_run_stop),
    ROUTE("/api/run/program", HTTP_GET, handler_run_program),
    ROUTE("/api/run/results", HTTP_GET, handler_results),
    ROUTE("/api/run/results.csv", HTTP_GET, handler_results_csv),
    ROUTE("/api/auto_off", HTTP_GET, handler_auto_off_get),
    ROUTE("/api/auto_off", HTTP_PUT, handler_auto_off_put),
    ROUTE("/api/auto_off", HTTP_DELETE, handler_auto_off_delete),
};
static_assert(sizeof(API_RUN_ROUTES) / sizeof(API_RUN_ROUTES[0]) == API_RUN_ROUTE_COUNT,
              "update API_RUN_ROUTE_COUNT in api.h");

} // extern "C"
