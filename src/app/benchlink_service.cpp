#include "benchlink_service.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "api_requests.h"
#include "battery_lib.h"
#include "bench/bench_device.h"
#include "bench/bench_pair.h"
#include "bench_rules.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "health.h"
#include "mem.h"
#include "ota_github.h"
#include "program_lib.h"
#include "psu_charge.h"
#include "psu_events.h"
#include "psu_mqtt.h"
#include "psu_run.h"
#include "psu_service.h"
#include "recorder.h"
#include "sdkconfig.h"
#include "store.h"
#include "timeutil.h"
#include "version.h"
#include "wifi_manager.h"

namespace {

using rdc::bench::Answer;
using rdc::bench::Op;
using rdc::bench::Request;

const char *TAG = "bench";

// The TLS handshake runs on this task (about 7 KB), and the JSON of the answers.
// In PSRAM. The library takes JSON 32 levels deep, and ArduinoJson needs up to 0.7 KB for each level when it
// copies a message: 22 KB, on top of about 6 KB.
constexpr uint32_t kTaskStack = 40960;
constexpr UBaseType_t kTaskPriority = 4; // below httpd (5) and the psu task (10)
// As the httpd task, which runs the same requests, minus the web server's own part.
constexpr uint32_t kJobStack = 10240;
// Of the requests that need no flash: a charge start uses 8.9 KB (measured in the built image).
constexpr uint32_t kJobStackExt = 16384;
constexpr uint32_t kPairStack = 12288; // one TLS handshake (about 7 KB), and saving the settings
constexpr uint32_t kAwayStack = 6144; // psu_service_set_output parses the body and builds the state
constexpr int64_t kEventMaxAgeMs = 5 * 60 * 1000; // older events (after a long absence) stay in the log only
constexpr size_t kEventsPerTick = 4;
constexpr uint32_t kOnlineTickMs = 10;   // how soon a request (and STOP) is seen
constexpr uint32_t kIdleTickMs = 100;
constexpr int64_t kModelWaitMs = 10000;  // after the start: the supply's model decides the ranges
constexpr int64_t kAwayTickMs = 500;
constexpr size_t kJsonLen = 8192;        // as the REST API's buffers
constexpr size_t kErrLen = 200;
constexpr size_t kAnswerMax = 2 * 1024 * 1024; // a CSV that is longer must be asked for in parts
// While the device is built and connects, allocations from this size on go to PSRAM: the
// description's JSON is about 60 KB for a moment, and internal RAM is the real limit (CLAUDE.md).
constexpr size_t kExtMallocFrom = 512;

// --- configuration (NVS bench/cfg, bench/key) ---------------------------------------------------

struct Config {
    bool enabled = false;
    uint32_t off_after_s = 0; // 0 = the output goes on while Benchlink is away
    char hub[rdc::bench::kHubMax + 1] = "";
    char device[rdc::bench::kDeviceMax + 1] = "";
    char key[rdc::bench::kKeyMax + 1] = ""; // secret: never sent back
};

// NVS blob "bench/cfg", format 1 (store.h key table). Never change this layout: a new format gets a
// new version and the old one is read for migration.
struct CfgV1 {
    uint8_t enabled; // 0/1
    uint8_t reserved[3];
    uint32_t off_after_s;
    char hub[204];   // NUL-terminated, at most 200 bytes
    char device[68]; // at most 64
};
struct CfgBlob {
    static constexpr uint16_t kVersion = 1;
    uint16_t version = kVersion;
    uint16_t size = sizeof(CfgBlob);
    uint32_t crc = 0; // CRC-32 of `data`
    CfgV1 data;
};
static_assert(sizeof(CfgBlob) == 288, "bench/cfg v1 is 288 bytes: never change it");
constexpr const char *kNs = "bench";
constexpr const char *kKeyCfg = "cfg";
constexpr const char *kKeyKey = "key";

template <size_t N, size_t M>
void copy_str(char (&dst)[N], const char (&src)[M]) {
    const size_t n = strnlen(src, (M < N ? M : N) - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

bool complete(const Config &c) {
    char hub[rdc::bench::kHubMax + 1];
    return rdc::bench::normalize_hub(c.hub, hub, sizeof(hub), nullptr, 0) &&
           rdc::bench::check_device_id(c.device, nullptr, 0) && rdc::bench::check_key(c.key, nullptr, 0);
}

Config load_config() {
    Config c;
    size_t stored = 0;
    if (!store_blob_size(kNs, kKeyCfg, &stored)) {
        return c; // never saved: off
    }
    CfgBlob b;
    size_t n = sizeof(b);
    if (stored != sizeof(b) || !store_get_blob(kNs, kKeyCfg, &b, &n) || n != sizeof(b) ||
        b.version != CfgBlob::kVersion || b.size != sizeof(b) ||
        b.crc != esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data))) {
        ESP_LOGW(TAG, "bench/cfg not usable: Benchlink stays off");
        return c;
    }
    c.enabled = b.data.enabled != 0;
    c.off_after_s = b.data.off_after_s;
    copy_str(c.hub, b.data.hub);
    copy_str(c.device, b.data.device);
    store_get_str(kNs, kKeyKey, c.key, sizeof(c.key), "");
    if (!rdc::bench::check_off_after(c.off_after_s, nullptr, 0)) {
        c.off_after_s = rdc::bench::kOffAfterMinS; // unreadable: the careful side
    }
    if (c.enabled && !complete(c)) {
        ESP_LOGW(TAG, "bench/cfg is not complete: Benchlink stays off");
        c.enabled = false;
    }
    return c;
}

bool save_config(const Config &c) {
    CfgBlob b;
    memset(&b.data, 0, sizeof(b.data));
    b.data.enabled = c.enabled ? 1 : 0;
    b.data.off_after_s = c.off_after_s;
    copy_str(b.data.hub, c.hub);
    copy_str(b.data.device, c.device);
    b.crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data));
    return store_set_blob(kNs, kKeyCfg, &b, sizeof(b));
}

bool save_key(const char *key) {
    return key[0] != '\0' ? store_set_str(kNs, kKeyKey, key) : store_erase(kNs, kKeyKey);
}

// "benchlink.example.com:8799" of the address, for the sentences.
void host_of(const char *hub, char *out, size_t len) {
    const char *p = strstr(hub, "://");
    p = p != nullptr ? p + 3 : hub;
    snprintf(out, len, "%.*s", static_cast<int>(strcspn(p, "/")), p);
}

// --- shared with the httpd task (under g_mtx) ---------------------------------------------------------

enum class ConnState : uint8_t { off, waiting_wifi, connecting, connected, error };

const char *conn_state_name(ConnState s) {
    switch (s) {
        case ConnState::off: return "off";
        case ConnState::waiting_wifi: return "waiting";
        case ConnState::connecting: return "connecting";
        case ConnState::connected: return "connected";
        case ConnState::error: return "error";
    }
    return "off";
}

struct Status {
    ConnState state = ConnState::off;
    char text[240] = "Benchlink is off.";
    int64_t since_ms = -1;
    uint32_t connects = 0;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
Config g_cfg;                // under g_mtx
uint32_t g_cfg_gen = 0;      // under g_mtx: counts the changes
Status g_status;             // under g_mtx
bool g_started = false;
TaskHandle_t g_task = nullptr;
std::atomic<bool> g_online{false};

enum class PairState : uint8_t { none, running, done, failed };
struct Pairing {
    PairState state = PairState::none;
    bool again = false; // failed, but the same link or code still works
    char text[320] = "";
};
Pairing g_pair;                       // under g_mtx: the last one, never a link, code or key
std::atomic<bool> g_pairing{false};   // one is running: the settings do not change meanwhile
constexpr const char *kPairing = "The controller is being paired with Benchlink. Try again in a moment.";

void lock() { xSemaphoreTake(g_mtx, portMAX_DELAY); }
void unlock() { xSemaphoreGive(g_mtx); }

void set_status(ConnState st, const char *text) {
    lock();
    if (g_status.state != st) {
        g_status.since_ms = time_ms_since_boot();
        if (st == ConnState::connected) {
            g_status.connects++;
        }
    }
    g_status.state = st;
    snprintf(g_status.text, sizeof(g_status.text), "%s", text);
    unlock();
}

void event(psu_event_level_t level, const char *name, const char *text) { psu_service_event(level, name, text); }

bool wifi_up() {
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    return ws.sta_state == WIFI_STA_CONNECTED;
}

// --- the work --------------------------------------------------------------------------------------

struct Job {
    std::atomic<int> state{0}; // 0 free, 1 running, 2 done (the task waits to be deleted)
    uint32_t ticket = 0;
    uint32_t device = 0;       // of which BenchDevice: another one gets no answer
    uint32_t generation = 0;   // psu_run_generation() when it was accepted: a stop from then on cancels a start
    Request req;
    Answer answer;
    TaskHandle_t task = nullptr;
};

// These neither read nor write the flash, so their stack can be in PSRAM.
bool without_flash(Op op) {
    return op == Op::profiles || op == Op::charge_check || op == Op::charge_start || op == Op::run_results ||
           op == Op::history_recent;
}

struct Sink {
    Answer *a;
    bool full = false;
};

int write_answer(void *ctx, const char *data, size_t len) {
    Sink *s = static_cast<Sink *>(ctx);
    if (s->a->json.size() + len > kAnswerMax || !s->a->json.append(data, len)) {
        s->full = true;
        return -1;
    }
    return 0;
}

void file_name(void *ctx, const char *name) { static_cast<Sink *>(ctx)->a->file = name; }

void refuse(Answer &a, int status, const char *text) {
    a.status = status;
    a.text = text;
}

// The result of a function in the style of the REST handlers: a status, an answer object or a sentence.
void take(Answer &a, int status, cJSON *out, const char *err) {
    a.status = status;
    if (out != nullptr) {
        char *text = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        if (text == nullptr) {
            return refuse(a, 500, "Out of memory.");
        }
        a.json.adopt(text);
    } else if (status != 200) {
        a.text = err != nullptr && err[0] != '\0' ? err : "The controller refused it.";
    }
}

void take_stream(Answer &a, int status, const Sink &s, const char *err) {
    if (s.full || status < 0) {
        a.json = rdc::bench::Text();
        return refuse(a, 507, "The answer is too long. Ask for a shorter part of it (from_s and to_s).");
    }
    a.status = status;
    if (status != 200) {
        a.text = err;
    }
}

void run_job(Job &j) {
    const Request &r = j.req;
    Answer &a = j.answer;
    char err[kErrLen] = "";
    cJSON *out = nullptr;
    const bool raw = r.body.empty() || r.op == Op::program_create || r.op == Op::program_update; // parsed there
    cJSON *body = raw ? nullptr : cJSON_Parse(r.body.c_str());
    if (!raw && body == nullptr) {
        return refuse(a, 500, "Out of memory.");
    }
    Sink sink{&a};
    const char *id = r.id.c_str();
    switch (r.op) {
        case Op::limits_set: {
            const int st = psu_service_limits_put(PSU_SRC_BENCHLINK, r.body.c_str(), err, sizeof(err));
            take(a, st, nullptr, err);
            break;
        }
        case Op::preset_put: {
            const int st = psu_service_preset_put(PSU_SRC_BENCHLINK, r.n, r.body.c_str(), err, sizeof(err));
            take(a, st, nullptr, err);
            break;
        }
        case Op::profiles: {
            const int st = charge_profiles_brief(&out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::batteries: {
            const int st = battery_lib_list(&out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::battery_create: {
            const int st = battery_lib_create(body, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::battery_update: {
            const int st = battery_lib_update(id, body, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::battery_delete: {
            const int st = battery_lib_delete(id, err, sizeof(err));
            take(a, st, nullptr, err);
            break;
        }
        case Op::battery_history: {
            const int st = battery_lib_sessions(id, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::charge_check:
        case Op::charge_start: {
            const int st = charge_request(body, j.generation, r.op == Op::charge_start, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::programs: {
            const int st = program_lib_list(write_answer, &sink) == 0 ? 200 : -1;
            take_stream(a, st, sink, err);
            break;
        }
        case Op::program_get: {
            const int st = program_lib_get(id, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::program_create: {
            const int st = program_lib_create(r.body.c_str(), r.body.size(), &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::program_update: {
            const int st = program_lib_update(id, r.body.c_str(), r.body.size(), &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::program_delete: {
            const int st = program_lib_delete(id, err, sizeof(err));
            take(a, st, nullptr, err);
            break;
        }
        case Op::run_check:
        case Op::run_start: {
            const int st = run_request(body, j.generation, r.op == Op::run_start, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::run_results: {
            const int st = run_results_write(write_answer, &sink, err, sizeof(err));
            take_stream(a, st, sink, err);
            break;
        }
        case Op::recordings: {
            const int st = recorder_list(write_answer, &sink, err, sizeof(err));
            take_stream(a, st, sink, err);
            break;
        }
        case Op::recording_start: {
            const int st = recorder_start_manual(body, &out, err, sizeof(err));
            take(a, st, out, err);
            break;
        }
        case Op::recording_stop:
            take(a, 200, recorder_stop_manual(), err);
            break;
        case Op::recording_marker: {
            const int st = recorder_add_marker(id, body, err, sizeof(err));
            take(a, st, nullptr, err);
            break;
        }
        case Op::recording_delete: {
            const int st = recorder_delete(id, err, sizeof(err));
            take(a, st, nullptr, err);
            break;
        }
        case Op::recording_data: {
            const int st = recorder_data_query(id, r.query.c_str(), write_answer, &sink, err, sizeof(err));
            take_stream(a, st, sink, err);
            break;
        }
        case Op::recording_csv: {
            a.csv = true;
            const int st = recorder_csv(id, r.query.c_str(), file_name, write_answer, &sink, err, sizeof(err));
            take_stream(a, st, sink, err);
            break;
        }
        case Op::history_recent: {
            const int64_t since = time_ms_since_boot() - static_cast<int64_t>(r.n) * 60000;
            const char *mp = strstr(r.query.c_str(), "max_points=");
            const int st = psu_service_history(since > 0 ? since : 0, nullptr, mp != nullptr ? atoi(mp + 11) : 300,
                                               write_answer, &sink, err, sizeof(err));
            take_stream(a, st, sink, err);
            break;
        }
        case Op::history_long: {
            char q[120], from[32];
            const int64_t now = time_unix_ms();
            if (now <= 0 || !time_format_iso(now - static_cast<int64_t>(r.n) * 60000, from, sizeof(from))) {
                refuse(a, 409, "The controller's clock is not set, so it can only show the last 10 minutes.");
                break;
            }
            snprintf(q, sizeof(q), "from_utc=%s&%s", from, r.query.c_str());
            const int st = recorder_long_history(q, write_answer, &sink, err, sizeof(err));
            take_stream(a, st, sink, err);
            break;
        }
        default:
            refuse(a, 500, "The controller does not know this request.");
            break;
    }
    cJSON_Delete(body);
}

// In the controller's log: who changed what through Benchlink.
void tell(const Request &r, const Answer &a, const std::string &by) {
    const char *what = rdc::bench::deed(r);
    if (what == nullptr || a.status < 200 || a.status > 299) {
        return;
    }
    char text[120];
    snprintf(text, sizeof(text), "%s: %s.", by.c_str(), what);
    event(PSU_EV_INFO, "benchlink_action", text);
}

void job_task(void *arg) {
    Job *j = static_cast<Job *>(arg);
    const std::string by = rdc::bench::who(j->req.by);
    psu_service_bench_name(by.c_str());
    run_job(*j);
    psu_service_bench_name(nullptr);
    tell(j->req, j->answer, by);
    j->state.store(2);
    vTaskSuspend(nullptr); // the benchlink task deletes this one
}

class Service final : public rdc::bench::Backend {
 public:
    Job job;
    uint32_t device_no = 0;

    void view(rdc::bench::View &out) override {
        psu_service_mqtt_view(v_);
        out = rdc::bench::View();
        out.state = v_.state;
        out.v_bat = v_.v_bat;
        out.ovp = v_.ovp;
        out.ocp = v_.ocp;
        out.trip = v_.trip;
        out.simulated = v_.simulated;
        out.charge_active = v_.charge.active || v_.charge_waiting;
        out.charge_waiting = v_.charge_waiting;
        out.soc = v_.charge.soc;
        out.run_active = v_.run.active;
        if (v_.run.active && v_.run_max_ms > 0 && v_.run.elapsed_ms) {
            const float p = static_cast<float>(*v_.run.elapsed_ms) / static_cast<float>(v_.run_max_ms);
            out.run_progress = p > 1.0f ? 1.0f : p;
        }
        const char *doing = v_.charge.active ? v_.charge.text : v_.run.active ? v_.run.text : nullptr;
        rdc::copy_text(out.doing.data(), out.doing.size(), doing != nullptr ? doing : "");
    }

    void stop(const std::string &by) override { psu_service_stop_named(PSU_SRC_BENCHLINK, rdc::bench::who(by).c_str()); }

    void quick(const Request &r, Answer &a) override {
        char err[kErrLen] = "";
        cJSON *out = nullptr;
        int st = 200;
        const std::string by = rdc::bench::who(r.by);
        psu_service_bench_name(by.c_str());
        psu_brief_t before;
        psu_service_brief(&before);
        switch (r.op) {
            case Op::set_output: st = psu_service_set_output(PSU_SRC_BENCHLINK, r.body.c_str(), buf_, kJsonLen, err, sizeof(err)); break;
            case Op::stop_release: st = psu_service_stop_release(PSU_SRC_BENCHLINK, err, sizeof(err)); break;
            case Op::protection_reset: st = psu_service_protection_reset(PSU_SRC_BENCHLINK, err, sizeof(err)); break;
            case Op::protection_set: st = psu_service_protection_set(PSU_SRC_BENCHLINK, r.body.c_str(), err, sizeof(err)); break;
            case Op::preset_recall: st = psu_service_preset_recall(PSU_SRC_BENCHLINK, r.n, err, sizeof(err)); break;
            case Op::supply_settings: st = psu_service_supply_settings(PSU_SRC_BENCHLINK, r.body.c_str(), err, sizeof(err)); break;
            case Op::auto_off_get: out = psu_auto_off_get(); break;
            case Op::auto_off_clear: out = psu_auto_off_delete(); break;
            case Op::auto_off_set: {
                cJSON *body = cJSON_Parse(r.body.c_str());
                st = body != nullptr ? psu_auto_off_put(body, &out, err, sizeof(err)) : 500;
                cJSON_Delete(body);
                break;
            }
            case Op::charge_get: out = psu_charge_get(); break;
            case Op::charge_stop: out = psu_charge_stop(PSU_SRC_BENCHLINK); break;
            case Op::run_get: out = psu_run_get(); break;
            case Op::run_stop: out = psu_run_stop(PSU_SRC_BENCHLINK); break;
            case Op::limits_get:
                st = psu_service_limits_json(buf_, kJsonLen) > 0 && a.json.append(buf_, strlen(buf_)) ? 200 : 500;
                break;
            case Op::presets_get: out = presets(); break;
            case Op::info: out = info(); break;
            case Op::health:
                out = cJSON_CreateObject();
                cJSON_AddNumberToObject(out, "uptime_ms", static_cast<double>(time_ms_since_boot()));
                health_add_json(out);
                break;
            case Op::update_check: st = ota_github_start_check(err, sizeof(err)) ? 200 : 409; break;
            case Op::update_result: out = update_result(); break;
            case Op::update_install:
                if (psu_service_output_on() || psu_service_owns_output_engine(nullptr, 0)) {
                    st = 409;
                    snprintf(err, sizeof(err), "The output is on, or a charge or a program is running. End it first: the controller restarts.");
                } else if (!ota_github_start_install(r.id.c_str(), err, sizeof(err))) {
                    st = 409;
                } else {
                    char text[120];
                    snprintf(text, sizeof(text), "Installing an update from GitHub (asked for by %s).", by.c_str());
                    event(PSU_EV_INFO, "ota_started", text);
                    a.text = "The update is being installed. The controller then restarts and comes back in about a minute.";
                }
                break;
            default: st = 500; break;
        }
        psu_service_bench_name(nullptr);
        take(a, st, out, err);
        const bool asked_on = r.op == Op::set_output && r.body.find("\"on\":true") != std::string::npos;
        if (r.op != Op::set_output || !before.output_known || before.output_on != asked_on) {
            tell(r, a, by); // "on" for an output that is on changes nothing
        }
    }

    bool start(uint32_t ticket, Request &&r) override {
        if (job.state.load() != 0) {
            return false; // also when it just ended: its answer is still to be given (reap)
        }
        const bool ext = without_flash(r.op);
        job.ticket = ticket;
        job.device = device_no;
        job.generation = psu_run_generation();
        job.req = std::move(r);
        job.answer = Answer();
        job.state.store(1);
        if (xTaskCreateWithCaps(job_task, "bl_job", ext ? kJobStackExt : kJobStack, &job, kTaskPriority, &job.task,
                                ext ? MALLOC_CAP_SPIRAM : (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) != pdPASS) {
            ESP_LOGW(TAG, "no memory for a request's task");
            job.state.store(0);
            return false;
        }
        return true;
    }

    // The finished job: its task ends here, and its answer goes to the device that asked (nullptr: there
    // is none any more).
    void reap(rdc::bench::BenchDevice *dev) {
        if (job.state.load() != 2) {
            return;
        }
        while (eTaskGetState(job.task) != eSuspended) {
            vTaskDelay(1); // between its last store and its suspend
        }
        vTaskDeleteWithCaps(job.task);
        job.task = nullptr;
        Answer a = std::move(job.answer);
        job.answer = Answer();
        job.req = Request();
        const uint32_t ticket = job.ticket;
        const bool mine = job.device == device_no;
        job.state.store(0);
        if (dev != nullptr && mine) {
            dev->done(ticket, std::move(a));
        }
    }

    bool settled(bool presets) override {
        return psu_service_writes_settled() && (!presets || psu_service_presets_settled());
    }
    uint32_t settled_mark() override { return psu_service_settled_mark(); }
    bool settled_since(uint32_t mark, bool presets) override {
        return psu_service_settled_since(mark) && (!presets || psu_service_presets_settled());
    }
    uint32_t write_failures() override { return psu_service_write_failures(); }
    bool update_check_done() override {
        ota_github_check_state_t st;
        ota_github_get_check(&check_, &st);
        return st != OTA_GH_CHECK_CHECKING;
    }

    rdc::bench::Ratings ratings() {
        rdc::bench::Ratings r;
        psu_service_mqtt_view(v_);
        if (v_.ratings_known) {
            snprintf(r.model.data(), r.model.size(), "%s", v_.model);
            r.v_max = v_.v_max;
            r.i_max = v_.i_max;
            r.ovp_max = v_.ovp_max;
            r.ocp_max = v_.ocp_max;
        }
        return r;
    }

 private:
    cJSON *supply() { return psu_service_supply_json(buf_, kJsonLen) > 0 ? cJSON_Parse(buf_) : nullptr; }

    cJSON *presets() {
        cJSON *s = supply();
        cJSON *o = cJSON_CreateObject();
        cJSON *p = cJSON_DetachItemFromObjectCaseSensitive(s, "presets");
        cJSON_AddItemToObject(o, "presets", p != nullptr ? p : cJSON_CreateNull());
        cJSON_Delete(s);
        return o;
    }

    cJSON *info() {
        cJSON *o = cJSON_CreateObject();
        cJSON *s = supply();
        cJSON_DeleteItemFromObjectCaseSensitive(s, "presets");     // get_presets
        cJSON_DeleteItemFromObjectCaseSensitive(s, "calibration"); // raw registers
        cJSON_AddItemToObject(o, "supply", s != nullptr ? s : cJSON_CreateNull());
        cJSON_AddBoolToObject(o, "simulated", v_.simulated);
        cJSON *c = cJSON_AddObjectToObject(o, "controller");
        cJSON_AddStringToObject(c, "version", FIRMWARE_VERSION);
        wifi_status_t ws;
        wifi_manager_get_status(&ws);
        cJSON_AddStringToObject(c, "address", ws.ip);
        cJSON_AddNumberToObject(c, "uptime_s", static_cast<double>(time_ms_since_boot() / 1000));
        char iso[32];
        if (time_is_valid() && time_format_iso(time_unix_ms(), iso, sizeof(iso))) {
            cJSON_AddStringToObject(c, "time_utc", iso);
        } else {
            cJSON_AddNullToObject(c, "time_utc");
        }
        return o;
    }

    cJSON *update_result() {
        ota_github_check_state_t st;
        ota_github_get_check(&check_, &st);
        cJSON *o = cJSON_CreateObject();
        const bool have = st == OTA_GH_CHECK_DONE;
        cJSON_AddStringToObject(o, "current", FIRMWARE_VERSION);
        cJSON_AddItemToObject(o, "latest", have ? cJSON_CreateString(check_.latest) : cJSON_CreateNull());
        cJSON_AddBoolToObject(o, "newer", have && check_.newer);
        cJSON_AddBoolToObject(o, "prerelease", have && check_.prerelease);
        cJSON_AddBoolToObject(o, "installable", have && check_.newer && check_.asset_url[0] != '\0');
        cJSON_AddItemToObject(o, "error", have ? cJSON_CreateNull() : cJSON_CreateString(check_.error[0] != '\0' ? check_.error : "The check did not finish."));
        return o;
    }

    PsuMqttView v_;
    ota_github_check_t check_{};
    char buf_[kJsonLen];
};

// --- the task ----------------------------------------------------------------------------------------

struct Ctx {
    benchlink::IdfPlatform platform;
    Service service;
    ext_ptr<rdc::bench::BenchDevice> dev;
    Config cfg;
    uint32_t cfg_gen = 0;
    rdc::bench::Ratings ratings;
    bool was_online = false;
    bool failure_told = false; // benchlink_failed once per series of failed attempts
    bool wifi = false;
    uint32_t ev_cursor = 0;
    rdc::Event evs[kEventsPerTick];
    char away_answer[kJsonLen]; // of the away task: the state after its "off" (not used)
};
Ctx *g_ctx = nullptr;

// Building the device and connecting allocate much for a moment: from kExtMallocFrom on into PSRAM.
class ExtMalloc {
 public:
    explicit ExtMalloc(bool on) : on_(on) {
        if (on_) {
            heap_caps_malloc_extmem_enable(kExtMallocFrom);
        }
    }
    ~ExtMalloc() {
        if (on_) {
            heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
        }
    }

 private:
    bool on_;
};

void drop_device(Ctx &x) {
    if (x.dev) {
        x.dev->end();
        x.dev.reset();
        x.service.device_no++; // an answer for the old one goes nowhere
    }
    g_online.store(false);
    x.was_online = false;
}

// "http://192.168.1.20"; "" without Wi-Fi.
std::string own_page() {
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    return ws.sta_state == WIFI_STA_CONNECTED && ws.ip[0] != '\0' ? std::string("http://") + ws.ip : std::string();
}

void make_device(Ctx &x) {
    ExtMalloc ext(true);
    rdc::bench::Identity id;
    id.hub = x.cfg.hub;
    id.device_id = x.cfg.device;
    id.key = x.cfg.key;
    id.firmware = FIRMWARE_VERSION;
    id.off_after_s = x.cfg.off_after_s;
    id.local_url = own_page();
    x.dev = ext_new<rdc::bench::BenchDevice>(x.platform, x.service, id, x.ratings);
    if (!x.dev || !x.dev->begin()) {
        x.dev.reset();
        set_status(ConnState::error, "The connection could not be set up (see the boot log).");
    }
}

// The library's "offline: <why>; retry in 5 s" as a sentence for the settings page.
void failure_text(const Ctx &x, const char *host, char *out, size_t len) {
    std::string why = x.dev->device().status();
    if (why.rfind("offline: ", 0) == 0) {
        why.erase(0, 9);
    }
    const size_t semi = why.rfind("; retry in");
    if (semi != std::string::npos) {
        why.erase(semi);
    }
    const bool refused = why.find("401") != std::string::npos || why.find("403") != std::string::npos;
    if (refused) {
        snprintf(out, len, "%s refused the device ID or the key. Check both in the Benchlink dashboard (%.80s).", host, why.c_str());
    } else {
        snprintf(out, len, "No connection to %s: %.120s. The controller tries again by itself.", host, why.c_str());
    }
}

void follow_connection(Ctx &x) {
    char host[80], text[240];
    host_of(x.cfg.hub, host, sizeof(host));
    const bool online = x.dev->online();
    // Without Wi-Fi nothing gets through, though the library notices it only after up to a minute.
    g_online.store(online && x.wifi);
    if (online) {
        if (!x.was_online) {
            snprintf(text, sizeof(text), "Connected to %s as %s.", host, x.cfg.device);
            set_status(ConnState::connected, text);
            event(PSU_EV_INFO, "benchlink_connected", text);
            x.failure_told = false;
        }
    } else if (x.dev->device().state() == benchlink::Device::State::Waiting) {
        failure_text(x, host, text, sizeof(text));
        set_status(ConnState::error, text);
        if (x.was_online) {
            char lost[240];
            snprintf(lost, sizeof(lost), "The connection to Benchlink was lost. %.180s", text);
            event(PSU_EV_WARNING, "benchlink_disconnected", lost);
            x.failure_told = true;
        } else if (!x.failure_told) {
            event(PSU_EV_WARNING, "benchlink_failed", text);
            x.failure_told = true;
        }
    }
    x.was_online = online;
}

void send_events(Ctx &x) {
    uint32_t last = 0;
    const size_t n = psu_service_events_since(x.ev_cursor, x.evs, kEventsPerTick, &last);
    const int64_t now = time_ms_since_boot();
    const int64_t unix_now = time_unix_ms();
    for (size_t k = 0; k < n; k++) {
        const rdc::Event &e = x.evs[k];
        x.ev_cursor = e.id;
        const bool own = strncmp(e.name.data(), "benchlink_", 10) == 0 && strcmp(e.name.data(), "benchlink_lost_off") != 0;
        if (own || now - e.t_ms > kEventMaxAgeMs) {
            continue; // the hub knows its connections itself; old ones are in the controller's log
        }
        char utc[32] = "";
        const bool have_utc = unix_now > 0 && time_format_iso(unix_now - (now - e.t_ms), utc, sizeof(utc));
        x.dev->event(e, have_utc ? utc : nullptr);
    }
}

void step(Ctx &x) {
    const int64_t now = time_ms_since_boot();
    lock();
    const bool changed = g_cfg_gen != x.cfg_gen;
    if (changed) {
        x.cfg = g_cfg;
        x.cfg_gen = g_cfg_gen;
    }
    unlock();
    if (changed) {
        drop_device(x);
        x.failure_told = false;
    }
    x.service.reap(x.dev.get());
    psu_service_set_benchlink(x.cfg.enabled, g_online.load());
    if (!x.cfg.enabled) {
        set_status(ConnState::off, "Benchlink is off.");
        return;
    }
    const bool wifi = wifi_up();
    const bool wifi_came = wifi && !x.wifi;
    x.wifi = wifi;
    if (!wifi && !(x.dev && x.dev->online())) {
        g_online.store(false);
        x.was_online = false;
        set_status(ConnState::waiting_wifi, "Waiting for the Wi-Fi connection.");
        return;
    }
    // Another supply has other ranges: a new description, so a new connection.
    const rdc::bench::Ratings r = x.service.ratings();
    if (r.model[0] == '\0' && !x.dev && now < kModelWaitMs) {
        return; // the supply answers within a few seconds, if there is one
    }
    if (r.model[0] != '\0' && !(r == x.ratings)) {
        x.ratings = r;
        drop_device(x);
    }
    if (wifi_came && x.dev && !x.dev->online()) {
        drop_device(x); // connects at once, not at the end of the pause between two attempts
    }
    if (!x.dev) {
        char host[80], text[140];
        host_of(x.cfg.hub, host, sizeof(host));
        snprintf(text, sizeof(text), "Connecting to %s.", host);
        set_status(ConnState::connecting, text);
        make_device(x);
        if (!x.dev) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            return;
        }
    }
    {
        ExtMalloc ext(!x.dev->online());
        x.dev->tick(time_ms_since_boot()); // not the time from above: an answer sent meanwhile may have taken seconds
    }
    follow_connection(x);
    if (x.dev->online()) {
        const std::string page = own_page();
        if (!page.empty()) {
            x.dev->local_url(page); // only another address is sent
        }
        send_events(x);
    }
}

void task(void *arg) {
    (void)arg;
    Ctx &x = *g_ctx;
    for (;;) {
        step(x);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(x.dev && x.dev->online() ? kOnlineTickMs : kIdleTickMs));
    }
}

// --- the output while Benchlink is away -------------------------------------------------------------

void away_task(void *arg) {
    (void)arg;
    using rdc::bench::AwayOff;
    AwayOff rule;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kAwayTickMs));
        const int64_t now = time_ms_since_boot();
        lock();
        const bool enabled = g_cfg.enabled;
        const uint32_t after = g_cfg.off_after_s;
        unlock();
        rule.configure(now, enabled, after);
        psu_brief_t b;
        psu_service_brief(&b);
        AwayOff::Supply now_is;
        now_is.answers = b.link == PSU_LINK_OK;
        now_is.local = b.local;
        now_is.off = b.output_known && !b.output_on;
        now_is.engine = b.engine_active;
        now_is.settled = psu_service_writes_settled();
        char text[160];
        switch (rule.step(now, g_online.load(), now_is)) {
            case AwayOff::Act::none: break;
            case AwayOff::Act::switch_off: {
                char err[kErrLen] = "";
                if (psu_service_set_output(PSU_SRC_BENCHLINK, "{\"on\":false}", g_ctx->away_answer,
                                           sizeof(g_ctx->away_answer), err, sizeof(err)) != 200) {
                    ESP_LOGW(TAG, "off while Benchlink is away: %s", err); // given again
                }
                break;
            }
            case AwayOff::Act::confirmed:
                snprintf(text, sizeof(text), "Benchlink has been away for %lu s: the output was switched off (Settings \xE2\x80\xBA Benchlink).",
                         static_cast<unsigned long>(after));
                event(PSU_EV_WARNING, "benchlink_lost_off", text);
                break;
            case AwayOff::Act::alarm:
                if (b.link != PSU_LINK_NONE) { // no supply was ever found: nothing to switch off
                    event(PSU_EV_ALARM, "benchlink_lost_off",
                          "Benchlink is away, but the output is not confirmed off yet. The controller goes on trying.");
                }
                break;
        }
    }
}

// --- the PUT ----------------------------------------------------------------------------------------

// A text field: absent keeps the value.
bool get_text(const cJSON *body, const char *key, const char *&out, char *err, size_t err_len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, key);
    if (v == nullptr) {
        return true;
    }
    if (!cJSON_IsString(v)) {
        snprintf(err, err_len, "\"%s\" must be text.", key);
        return false;
    }
    out = v->valuestring;
    return true;
}

// Saves a new configuration and applies it at once. False: NVS could not store it, and nothing changed.
// Called by one task at a time: the httpd task, or "bl_pair" while g_pairing keeps the others out.
bool store_and_apply(const Config &before, const Config &c) {
    // Two NVS entries, and the power can go between them. A key must never meet an address or device ID
    // it does not belong to, so it is removed first and the new one is written last: a cut leaves the
    // connection without a key, and so off.
    const bool key_changed = strcmp(before.key, c.key) != 0;
    const bool rebound = strcmp(c.hub, before.hub) != 0 || strcmp(c.device, before.device) != 0;
    bool ok = !((rebound || key_changed) && before.key[0] != '\0') || save_key("");
    ok = ok && save_config(c) && (!(rebound || key_changed) || save_key(c.key));
    if (!ok && (rebound || key_changed)) { // back to what it was, in the same order
        const auto old_stored = [&before] {
            const Config now = load_config();
            return strcmp(now.hub, before.hub) == 0 && strcmp(now.device, before.device) == 0;
        };
        if (old_stored() || (save_key("") && save_config(before))) {
            save_key(before.key);
        }
    }
    if (!ok) {
        return false;
    }
    const bool connection = c.enabled != before.enabled || key_changed || strcmp(c.hub, before.hub) != 0 ||
                            strcmp(c.device, before.device) != 0 || c.off_after_s != before.off_after_s;
    lock();
    g_cfg = c;
    if (connection) {
        g_cfg_gen++; // also for off_after_s: it is in the description
    }
    unlock();
    if (connection) {
        if (g_task != nullptr) {
            xTaskNotifyGive(g_task);
        }
        char host[80], text[160];
        host_of(c.hub, host, sizeof(host));
        if (!c.enabled) {
            snprintf(text, sizeof(text), "Benchlink: off.");
        } else if (c.off_after_s == 0) {
            snprintf(text, sizeof(text), "Benchlink: on, %s. The output goes on while Benchlink is away.", host);
        } else {
            snprintf(text, sizeof(text), "Benchlink: on, %s. The output goes off after %lu s without Benchlink.", host,
                     static_cast<unsigned long>(c.off_after_s));
        }
        event(PSU_EV_INFO, "benchlink_changed", text);
    }
    return true;
}

void set_pair(PairState state, bool again, const char *text) {
    lock();
    g_pair.state = state;
    g_pair.again = again;
    snprintf(g_pair.text, sizeof(g_pair.text), "%s", text);
    unlock();
}

int put(const cJSON *body, bool restore, char *err, size_t err_len) {
    if (!g_started) {
        snprintf(err, err_len, "Benchlink is not running (see the boot log).");
        return 409;
    }
    if (g_pairing.load()) {
        snprintf(err, err_len, "%s", kPairing);
        return 409;
    }
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "Send a JSON object.");
        return 422;
    }
    for (const cJSON *it = body->child; it != nullptr; it = it->next) {
        bool known = false;
        for (const char *k : {"enabled", "hub", "device_id", "key", "off_after_s"}) {
            known = known || strcmp(it->string, k) == 0;
        }
        if (!known) {
            snprintf(err, err_len, "Unknown field \"%.40s\".", it->string);
            return 422;
        }
    }
    lock();
    const Config before = g_cfg;
    unlock();
    Config c = before;
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(body, "enabled");
    if (en != nullptr && !cJSON_IsBool(en)) {
        snprintf(err, err_len, "\"enabled\" must be true or false.");
        return 422;
    }
    if (en != nullptr) {
        c.enabled = cJSON_IsTrue(en);
    }
    const cJSON *off = cJSON_GetObjectItemCaseSensitive(body, "off_after_s");
    if (cJSON_IsNull(off)) {
        c.off_after_s = 0;
    } else if (off != nullptr) {
        const double s = cJSON_IsNumber(off) ? off->valuedouble : -1;
        // 0 is not "at once": never is null.
        if (!(s >= 1 && s <= rdc::bench::kOffAfterMaxS && s == std::floor(s)) ||
            !rdc::bench::check_off_after(static_cast<uint32_t>(s), err, err_len)) {
            rdc::bench::check_off_after(1, err, err_len);
            return 422;
        }
        c.off_after_s = static_cast<uint32_t>(s);
    }
    const char *hub = nullptr, *device = nullptr, *key = nullptr;
    if (!get_text(body, "hub", hub, err, err_len) || !get_text(body, "device_id", device, err, err_len) ||
        !get_text(body, "key", key, err, err_len)) {
        return 422;
    }
    if (hub != nullptr) {
        c.hub[0] = '\0';
        if (hub[0] != '\0' && !rdc::bench::normalize_hub(hub, c.hub, sizeof(c.hub), err, err_len)) {
            return 422;
        }
    }
    if (device != nullptr) {
        if (device[0] != '\0' && !rdc::bench::check_device_id(device, err, err_len)) {
            return 422;
        }
        snprintf(c.device, sizeof(c.device), "%s", device);
    }
    // The key belongs to one device at one hub: with another address or device ID it is not sent there.
    if (strcmp(c.hub, before.hub) != 0 || strcmp(c.device, before.device) != 0) {
        c.key[0] = '\0';
    }
    if (key != nullptr) {
        if (key[0] != '\0' && !rdc::bench::check_key(key, err, err_len)) {
            return 422;
        }
        snprintf(c.key, sizeof(c.key), "%s", key);
    }
    if (c.enabled && restore && !complete(c)) {
        c.enabled = false; // the backup has no key
    }
    if (c.enabled && !complete(c)) {
        snprintf(err, err_len, "%s",
                 c.hub[0] == '\0'      ? "Enter the Benchlink address first, such as wss://benchlink.example.com."
                 : c.device[0] == '\0' ? "Enter the device ID first, as in the Benchlink dashboard."
                 : before.key[0] != '\0' && key == nullptr
                     ? "Enter the device key again: the saved one belongs to the previous address or device ID."
                     : "Enter the device key first. The Benchlink dashboard shows it once, when the device is added.");
        return 422;
    }
    if (!store_and_apply(before, c)) {
        snprintf(err, err_len, "The settings could not be saved (NVS); nothing was changed.");
        return 500;
    }
    set_pair(PairState::none, false, ""); // the last pairing's result is past
    return 200;
}

// --- pairing ----------------------------------------------------------------------------------------

struct PairJob {
    rdc::bench::PairRequest request; // secret
};

bool save_paired(const std::string &hub, const std::string &device, const std::string &key) {
    lock();
    const Config before = g_cfg;
    unlock();
    Config c = before; // off_after_s stays
    c.enabled = true;
    snprintf(c.hub, sizeof(c.hub), "%s", hub.c_str());
    snprintf(c.device, sizeof(c.device), "%s", device.c_str());
    snprintf(c.key, sizeof(c.key), "%s", key.c_str());
    return store_and_apply(before, c);
}

void pair_task(void *arg) {
    PairJob *job = static_cast<PairJob *>(arg);
    {
        benchlink::IdfPlatform net; // one of its own: the connection's stream stays untouched
        const rdc::bench::PairOutcome r = rdc::bench::pair_and_store(net, job->request, save_paired);
        delete job;
        set_pair(r.ok ? PairState::done : PairState::failed, r.again, r.text.c_str());
        ESP_LOGI(TAG, "pairing: %s", r.text.c_str()); // the event is "benchlink_changed", when it worked
    }
    ESP_LOGI(TAG, "pairing ended, stack: %u of %u bytes never used", static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
             static_cast<unsigned>(kPairStack));
    g_pairing.store(false);
    vTaskDelete(nullptr);
}

int start_pairing(const cJSON *body, char *err, size_t err_len) {
    if (!g_started) {
        snprintf(err, err_len, "Benchlink is not running (see the boot log).");
        return 409;
    }
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "Send a JSON object.");
        return 422;
    }
    for (const cJSON *it = body->child; it != nullptr; it = it->next) {
        if (strcmp(it->string, "link") != 0 && strcmp(it->string, "code") != 0 && strcmp(it->string, "hub") != 0) {
            snprintf(err, err_len, "Unknown field \"%.40s\".", it->string);
            return 422;
        }
    }
    const char *link = nullptr, *code = nullptr, *hub = nullptr;
    if (!get_text(body, "link", link, err, err_len) || !get_text(body, "code", code, err, err_len) ||
        !get_text(body, "hub", hub, err, err_len)) {
        return 422;
    }
    if ((link != nullptr) == (code != nullptr)) {
        snprintf(err, err_len, "Send either \"link\", or \"code\" and \"hub\".");
        return 422;
    }
    char digits[rdc::bench::kPairCodeLen + 1] = "", address[rdc::bench::kHubMax + 1] = "";
    if (code != nullptr) {
        if (!rdc::bench::parse_pair_code(code, digits, err, err_len)) {
            return 422;
        }
        if (hub == nullptr || hub[0] == '\0') {
            snprintf(err, err_len, "A code also needs the address of Benchlink, such as benchlink.example.com.");
            return 422;
        }
        if (!rdc::bench::normalize_hub(hub, address, sizeof(address), err, err_len)) {
            return 422;
        }
    } else if (link[0] == '\0' || strlen(link) > rdc::bench::kPairLinkMax) {
        snprintf(err, err_len, "This is not a pairing link. Copy it again from the Benchlink dashboard (Devices, + Add device).");
        return 422;
    }
    if (g_pairing.exchange(true)) {
        snprintf(err, err_len, "%s", kPairing);
        return 409;
    }
    PairJob *job = new (std::nothrow) PairJob();
    if (job != nullptr) {
        PsuMqttView *v = static_cast<PsuMqttView *>(mem_alloc_ext(sizeof(PsuMqttView)));
        char name[24] = "RD60xx";
        if (v != nullptr) {
            new (v) PsuMqttView();
            psu_service_mqtt_view(*v);
            if (v->model[0] != '\0') {
                snprintf(name, sizeof(name), "%s", v->model);
            }
            free(v);
        }
        char host[33];
        wifi_manager_get_hostname(host, sizeof(host));
        job->request.link_or_code = code != nullptr ? digits : link;
        job->request.address = address;
        job->request.name = name;
        job->request.label = host;
        set_pair(PairState::running, false, "Pairing with Benchlink.");
        // Its stack in internal RAM: it writes the flash.
        if (xTaskCreate(pair_task, "bl_pair", kPairStack, job, kTaskPriority, nullptr) == pdPASS) {
            return 202;
        }
        delete job;
    }
    set_pair(PairState::failed, true, "Not enough memory for pairing. Try again in a moment.");
    g_pairing.store(false);
    snprintf(err, err_len, "Not enough memory for pairing. Try again in a moment.");
    return 503;
}

void add_off_after(cJSON *o, uint32_t s) {
    cJSON_AddItemToObject(o, "off_after_s", s > 0 ? cJSON_CreateNumber(s) : cJSON_CreateNull());
}

} // namespace

// ------------------------------------------------------------------------------------------------

bool benchlink_start(void) {
    if (g_started) {
        return true;
    }
    g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    g_cfg = load_config();
    g_cfg_gen = 1;
    void *mem = mem_alloc_ext(sizeof(Ctx));
    if (mem == nullptr) {
        ESP_LOGW(TAG, "no memory for Benchlink: it stays off");
        return false;
    }
    g_ctx = new (mem) Ctx();
    // Before the connection: without it a set "switch the output off" would silently not work.
    if (xTaskCreateWithCaps(away_task, "bl_away", kAwayStack, nullptr, kTaskPriority, nullptr, MALLOC_CAP_SPIRAM) != pdPASS ||
        xTaskCreateWithCaps(task, "benchlink", kTaskStack, nullptr, kTaskPriority, &g_task, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "a Benchlink task could not start: Benchlink stays off");
        lock();
        g_cfg.enabled = false; // the away task may be there: it then does nothing
        unlock();
        return false;
    }
    g_started = true;
    ESP_LOGI(TAG, "Benchlink %s", g_cfg.enabled ? "on" : "off");
    return true;
}

cJSON *benchlink_json(void) {
    Config c;
    Status st;
    Pairing p;
    if (g_started) {
        lock();
        c = g_cfg;
        st = g_status;
        p = g_pair;
        unlock();
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON_AddBoolToObject(o, "enabled", c.enabled);
    cJSON_AddStringToObject(o, "hub", c.hub);
    cJSON_AddStringToObject(o, "device_id", c.device);
    cJSON_AddBoolToObject(o, "key_set", c.key[0] != '\0');
    add_off_after(o, c.off_after_s);
    cJSON *s = cJSON_AddObjectToObject(o, "status");
    cJSON_AddStringToObject(s, "state", conn_state_name(st.state));
    cJSON_AddStringToObject(s, "text", g_started ? st.text : "Benchlink is not running (see the boot log).");
    cJSON_AddItemToObject(s, "since_ms", st.since_ms >= 0 ? cJSON_CreateNumber(static_cast<double>(st.since_ms)) : cJSON_CreateNull());
    cJSON_AddNumberToObject(s, "connects", st.connects);
    static const char *const kPairStates[] = {"none", "running", "done", "failed"};
    cJSON *pair = cJSON_AddObjectToObject(o, "pair");
    cJSON_AddStringToObject(pair, "state", kPairStates[static_cast<size_t>(p.state)]);
    cJSON_AddStringToObject(pair, "text", p.text);
    cJSON_AddBoolToObject(pair, "again", p.again);
    return o;
}

int benchlink_pair(const cJSON *body, char *err, size_t err_len) { return start_pairing(body, err, err_len); }
bool benchlink_pairing(void) { return g_pairing.load(); }
void benchlink_hold_for_reboot(uint32_t max_ms) {
    for (uint32_t waited = 0; g_pairing.exchange(true) && waited < max_ms; waited += 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
int benchlink_put(const cJSON *body, char *err, size_t err_len) { return put(body, false, err, err_len); }
int benchlink_restore(const cJSON *body, char *err, size_t err_len) { return put(body, true, err, err_len); }

cJSON *benchlink_backup_json(void) {
    Config c;
    if (g_started) {
        lock();
        c = g_cfg;
        unlock();
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON_AddBoolToObject(o, "enabled", c.enabled);
    cJSON_AddStringToObject(o, "hub", c.hub);
    cJSON_AddStringToObject(o, "device_id", c.device);
    add_off_after(o, c.off_after_s);
    return o;
}
