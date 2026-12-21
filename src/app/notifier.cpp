// Notifications (notifier.h, docs/spec/mqtt-notify.md "Notifications").
//
// Thread model:
//   - The "notify" task reads new events from the ring (psu_service_events_since), hands them to
//     the core's Notifier (filter, rate limit, queue), takes the next message that is due, builds
//     its request with the core and sends it with esp_http_client, then reports the result to the
//     queue. It never writes flash, so its stack is in PSRAM. Only this task waits for the network.
//   - The httpd task (GET/PUT /api/notify, POST /api/notify/test) reads and changes the Notifier
//     and the settings under g_mtx; every call on the Notifier is bounded work on fixed memory. The
//     PUT saves NVS itself (internal stack).

#include "notifier.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <optional>

#include "device_id.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ha_discovery.h"
#include "mem.h"
#include "mqtt_service.h"
#include "notify.h"
#include "psu_events.h"
#include "psu_service.h"
#include "store.h"
#include "timeutil.h"
#include "wifi_manager.h"

namespace {

namespace nt = rdc::notify;

const char *TAG = "notify";

constexpr int64_t kIdleWaitMs = 1000;  // folded events are looked at about once a second
constexpr size_t kEventsPerTick = 8;
constexpr int kHttpTimeoutMs = 10000;  // one try; the queue retries (2 s, 10 s, then every 60 s)
// Never writes flash (the PUT handler saves NVS), so the stack is in PSRAM. 8 KB: the HTTP client
// and a TLS handshake (mbedTLS's buffers are allocated, in PSRAM).
constexpr uint32_t kTaskStack = 8192;
constexpr UBaseType_t kTaskPriority = 3; // below the MQTT task (4), httpd (5) and the psu task (10)

constexpr size_t kServerMax = 190;
constexpr size_t kTopicMax = 64;
constexpr size_t kTokenMax = 128;
constexpr size_t kSecretMax = 128;
constexpr const char *kDefaultServer = "https://ntfy.sh";

// --- configuration (NVS notify/...) -----------------------------------------------------------------

struct Config {
    bool ntfy_on = false;
    char ntfy_server[kServerMax + 1] = "https://ntfy.sh";
    char ntfy_topic[kTopicMax + 1] = "";
    char ntfy_token[kTokenMax + 1] = "";       // secret
    bool webhook_on = false;
    char webhook_url[nt::kUrlMax + 1] = "";
    char webhook_secret[kSecretMax + 1] = "";  // secret
};

// NVS blob "notify/cfg", format 1 (store.h key table). Never change this layout.
struct CfgV1 {
    uint8_t ntfy_on;    // 0/1
    uint8_t webhook_on; // 0/1
    uint8_t reserved[2];
    char ntfy_server[192]; // NUL-terminated, at most 190 bytes
    char ntfy_topic[68];   // at most 64
    char webhook_url[256]; // at most 255
};
struct CfgBlob {
    static constexpr uint16_t kVersion = 1;
    uint16_t version = kVersion;
    uint16_t size = sizeof(CfgBlob);
    uint32_t crc = 0; // CRC-32 of `data`
    CfgV1 data;
};
static_assert(sizeof(CfgBlob) == 528, "notify/cfg v1 is 528 bytes: never change it");
constexpr const char *kNs = "notify";
constexpr const char *kKeyCfg = "cfg";
constexpr const char *kKeyToken = "ntfy_token";
constexpr const char *kKeySecret = "wh_secret";
constexpr const char *kKeyEvents = "events";
constexpr size_t kEventsTextMax = nt::Filter::kMaxOverrides * 34; // "+name," per choice

template <size_t N, size_t M>
void copy_str(char (&dst)[N], const char (&src)[M]) {
    const size_t n = strnlen(src, (M < N ? M : N) - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

nt::NtfyConfig ntfy_of(const Config &c) {
    nt::NtfyConfig n;
    n.server = c.ntfy_server;
    n.topic = c.ntfy_topic;
    n.token = c.ntfy_token;
    return n;
}

nt::WebhookConfig webhook_of(const Config &c) {
    nt::WebhookConfig w;
    w.url = c.webhook_url;
    w.secret = c.webhook_secret;
    return w;
}

Config load_config() {
    Config c;
    size_t stored = 0;
    if (store_blob_size(kNs, kKeyCfg, &stored)) {
        CfgBlob b;
        size_t n = sizeof(b);
        if (stored != sizeof(b) || !store_get_blob(kNs, kKeyCfg, &b, &n) || n != sizeof(b) ||
            b.version != CfgBlob::kVersion || b.size != sizeof(b) ||
            b.crc != esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data))) {
            ESP_LOGW(TAG, "notify/cfg not usable: notifications stay off");
            return c;
        }
        c.ntfy_on = b.data.ntfy_on != 0;
        c.webhook_on = b.data.webhook_on != 0;
        copy_str(c.ntfy_server, b.data.ntfy_server);
        copy_str(c.ntfy_topic, b.data.ntfy_topic);
        copy_str(c.webhook_url, b.data.webhook_url);
    }
    store_get_str(kNs, kKeyToken, c.ntfy_token, sizeof(c.ntfy_token), "");
    store_get_str(kNs, kKeySecret, c.webhook_secret, sizeof(c.webhook_secret), "");
    // A channel whose stored settings no longer pass the core's check stays off.
    if (c.ntfy_on && !nt::check_ntfy(ntfy_of(c), nullptr, 0)) {
        c.ntfy_on = false;
    }
    if (c.webhook_on && !nt::check_webhook(webhook_of(c), nullptr, 0)) {
        c.webhook_on = false;
    }
    return c;
}

bool save_config(const Config &c) {
    CfgBlob b;
    memset(&b.data, 0, sizeof(b.data));
    b.data.ntfy_on = c.ntfy_on ? 1 : 0;
    b.data.webhook_on = c.webhook_on ? 1 : 0;
    copy_str(b.data.ntfy_server, c.ntfy_server);
    copy_str(b.data.ntfy_topic, c.ntfy_topic);
    copy_str(b.data.webhook_url, c.webhook_url);
    b.crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data));
    return store_set_blob(kNs, kKeyCfg, &b, sizeof(b));
}

// --- shared (under g_mtx) ---------------------------------------------------------------------------

struct ChannelStatus {
    char last_error[160] = ""; // the last failed try, "" after a delivery
    char test_error[160] = ""; // why the last test failed
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
Config g_cfg;
nt::Notifier *g_n = nullptr; // PSRAM (~12 KB)
ChannelStatus g_ch[nt::kChannels];
TaskHandle_t g_task = nullptr;
bool g_started = false;
char g_device_name[40] = "";
char g_device_id[8] = "";

void lock() {
    xSemaphoreTake(g_mtx, portMAX_DELAY);
}
void unlock() {
    xSemaphoreGive(g_mtx);
}

void wake() {
    TaskHandle_t t = g_task;
    if (t != nullptr) {
        xTaskNotifyGive(t);
    }
}

// The event's wall time ("2026-12-18T10:00:00Z") when the clock is set, else "".
void utc_of(int64_t t_ms, int64_t now, char *out, size_t len) {
    const int64_t unix_now = time_unix_ms();
    if (unix_now <= 0 || !time_format_iso(unix_now - (now - t_ms), out, len)) {
        out[0] = '\0';
    }
}

// --- the task (PSRAM) -----------------------------------------------------------------------------

struct Ctx {
    uint32_t ev_cursor = 0;
    rdc::Event evs[kEventsPerTick];
    nt::Message msg;
    nt::Request req; // ~5 KB
    Config cfg;
    char ui[64] = "";
};
Ctx *g_ctx = nullptr;

// A plain sentence for a failed request.
void http_sentence(esp_err_t e, int status, const char *url, char *out, size_t len) {
    // The host and port only, for the sentence: the sentence is readable without admin, so no
    // user name or password (before an '@'), path, query or fragment of the address goes in it.
    char host[80] = "";
    const char *h = strstr(url, "//");
    if (h != nullptr) {
        h += 2;
        size_t n = strcspn(h, "/?#");
        for (size_t k = n; k > 0; k--) {
            if (h[k - 1] == '@') { // userinfo ends at the last '@' of the authority
                h += k;
                n -= k;
                break;
            }
        }
        n = n < sizeof(host) - 1 ? n : sizeof(host) - 1;
        memcpy(host, h, n);
        host[n] = '\0';
    }
    if (e == ESP_OK) {
        if (status == 401 || status == 403) {
            snprintf(out, len, "%s refused it (HTTP %d): check the access token or the secret.", host, status);
        } else if (status == 404) {
            snprintf(out, len, "%s answered HTTP 404: check the address.", host);
        } else {
            snprintf(out, len, "%s answered HTTP %d.", host, status);
        }
        return;
    }
    switch (e) {
        case ESP_ERR_HTTP_CONNECT:
            snprintf(out, len, "No connection to %s (no network, an unknown name, or nothing answers there).", host);
            return;
        case ESP_ERR_HTTP_EAGAIN:
        case ESP_ERR_TIMEOUT:
            snprintf(out, len, "%s did not answer within %d s.", host, kHttpTimeoutMs / 1000);
            return;
        default:
            snprintf(out, len, "Sending to %s failed (%s).", host, esp_err_to_name(e));
            return;
    }
}

bool send(const nt::Request &r, char *err, size_t err_len) {
    esp_http_client_config_t c = {};
    c.url = r.url.data();
    c.method = HTTP_METHOD_POST;
    c.timeout_ms = kHttpTimeoutMs;
    c.crt_bundle_attach = esp_crt_bundle_attach; // https: the server's certificate against the bundle
    c.disable_auto_redirect = true;              // a POST is not repeated somewhere else
    c.buffer_size = 1024;
    c.buffer_size_tx = 1024;
    c.keep_alive_enable = false;
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (h == nullptr) {
        snprintf(err, err_len, "Out of memory for the HTTP client.");
        return false;
    }
    for (size_t k = 0; k < r.header_count; k++) {
        esp_http_client_set_header(h, r.headers[k].name.data(), r.headers[k].value.data());
    }
    esp_http_client_set_post_field(h, r.body.data(), static_cast<int>(r.body_len));
    const esp_err_t e = esp_http_client_perform(h);
    const int status = e == ESP_OK ? esp_http_client_get_status_code(h) : 0;
    esp_http_client_cleanup(h);
    if (e == ESP_OK && status >= 200 && status < 300) {
        return true;
    }
    http_sentence(e, status, r.url.data(), err, err_len);
    return false;
}

void ui_url(char *out, size_t len) {
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    if (ws.sta_state == WIFI_STA_CONNECTED && ws.ip[0] != '\0') {
        snprintf(out, len, "http://%s/", ws.ip);
    } else if (len > 0) {
        out[0] = '\0';
    }
}

void task(void *arg) {
    (void)arg;
    Ctx &x = *g_ctx;
    uint32_t last = 0;
    // From the oldest event in the ring: what was raised at boot (a charge or program not resumed,
    // an unknown model) is notified too. The queue gives up on anything not sent within 10 min.
    x.ev_cursor = 0;
    bool first_read = true;
    int64_t wait_ms = 0;
    for (;;) {
        if (wait_ms > 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
        }
        int64_t now = time_ms_since_boot();
        char utc_now[32];
        utc_of(now, now, utc_now, sizeof(utc_now));
        // New events: the filter, the rate limits, the queue.
        bool more_events = false;
        const size_t n = psu_service_events_since(x.ev_cursor, x.evs, kEventsPerTick, &last);
        if (n > 0) {
            lock();
            // The ring moved on past events not read yet (a long send, a burst): they never reached
            // the queue. Counted as dropped on every channel that is on, so the next message says so.
            if (!first_read && x.evs[0].id > x.ev_cursor + 1) {
                const uint32_t gap = x.evs[0].id - x.ev_cursor - 1;
                for (size_t c = 0; c < nt::kChannels; c++) {
                    if (g_n->channel_on(static_cast<nt::Channel>(c))) {
                        g_n->queue().lost(static_cast<nt::Channel>(c), gap);
                    }
                }
            }
            for (size_t k = 0; k < n; k++) {
                char utc[32];
                utc_of(x.evs[k].t_ms, now, utc, sizeof(utc));
                g_n->on_event(now, x.evs[k], utc);
                x.ev_cursor = x.evs[k].id;
            }
            unlock();
            more_events = n == kEventsPerTick;
        }
        first_read = false;
        // The next message that is due.
        nt::Job job;
        bool have = false;
        lock();
        g_n->poll(now, utc_now);
        if (g_n->queue().take(now, job)) {
            have = true;
            x.msg = g_n->queue().message(job);
            x.cfg = g_cfg;
        }
        const int64_t next = g_n->next_due_ms(now);
        unlock();
        if (!have) {
            const int64_t until = next - now;
            wait_ms = more_events ? 1 : (until < 10 ? 10 : (until > kIdleWaitMs ? kIdleWaitMs : until));
            continue;
        }
        // Build and send it, outside the lock: only this task waits for the network.
        ui_url(x.ui, sizeof(x.ui));
        nt::Sender s;
        s.device_name = g_device_name;
        s.device_id = g_device_id;
        s.ui_url = x.ui[0] != '\0' ? x.ui : nullptr;
        char err[160] = "";
        bool built = false;
        if (job.channel == nt::Channel::ntfy) {
            built = nt::ntfy_request(ntfy_of(x.cfg), s, x.msg, job.dropped_before, x.req);
        } else {
            built = nt::webhook_request(webhook_of(x.cfg), s, x.msg, job.dropped_before, x.req);
        }
        bool ok = false;
        if (!built) {
            snprintf(err, sizeof(err), "The %s settings are not complete.", job.channel == nt::Channel::ntfy ? "ntfy" : "webhook");
        } else {
            ok = send(x.req, err, sizeof(err));
        }
        now = time_ms_since_boot();
        lock();
        const nt::Outcome o = g_n->queue().done(now, job, ok);
        ChannelStatus &cs = g_ch[static_cast<size_t>(job.channel)];
        if (o == nt::Outcome::stale) {
            // the channel was switched off (or changed) while this was on its way: nothing to record
        } else if (ok) {
            cs.last_error[0] = '\0';
        } else {
            snprintf(cs.last_error, sizeof(cs.last_error), "%s", err);
        }
        if (o != nt::Outcome::stale && x.msg.kind == nt::MessageKind::test) {
            snprintf(cs.test_error, sizeof(cs.test_error), "%s", ok ? "" : err);
        }
        unlock();
        if (!ok && o != nt::Outcome::stale) {
            ESP_LOGW(TAG, "%s: %s (%s)", nt::channel_name(job.channel), err,
                     o == nt::Outcome::retry ? "tried again later" : "given up");
        }
        wait_ms = 0; // the next one at once
    }
}

// --- JSON ---------------------------------------------------------------------------------------

void add_str_or_null(cJSON *o, const char *key, const char *v) {
    if (v != nullptr && v[0] != '\0') {
        cJSON_AddStringToObject(o, key, v);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

void add_counts(cJSON *o, nt::Channel c, int64_t now) {
    g_n->queue().expire(now);
    const nt::Counts k = g_n->queue().counts(c);
    const ChannelStatus &cs = g_ch[static_cast<size_t>(c)];
    cJSON_AddNumberToObject(o, "sent", k.sent);
    cJSON_AddNumberToObject(o, "waiting", k.waiting);
    cJSON_AddNumberToObject(o, "dropped", k.dropped);
    cJSON_AddNumberToObject(o, "folded", g_n->rate(c).folded_total());
    const nt::TestState t = g_n->queue().test_state(c);
    cJSON_AddStringToObject(o, "test", nt::test_state_name(t));
    if (t == nt::TestState::failed) {
        cJSON_AddStringToObject(o, "test_error",
                                cs.test_error[0] != '\0' ? cs.test_error
                                                         : "It could not be sent within 30 s (no network?).");
    } else {
        cJSON_AddNullToObject(o, "test_error");
    }
    add_str_or_null(o, "last_error", cs.last_error);
}

bool only_keys(const cJSON *obj, const char *const *keys, size_t nkeys, const char *where, char *err, size_t err_len) {
    for (const cJSON *it = obj->child; it != nullptr; it = it->next) {
        bool known = false;
        for (size_t k = 0; k < nkeys; k++) {
            if (it->string != nullptr && strcmp(it->string, keys[k]) == 0) {
                known = true;
            }
        }
        if (!known) {
            snprintf(err, err_len, "Unknown field \"%.40s\"%s%s.", it->string != nullptr ? it->string : "",
                     where[0] != '\0' ? " in " : "", where);
            return false;
        }
    }
    return true;
}

// A text field of a channel: absent keeps it. False with a sentence when it is not text or too long.
bool take_text(const cJSON *obj, const char *key, char *out, size_t size, size_t max, const char *what, bool &given,
               char *err, size_t err_len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    given = v != nullptr;
    if (v == nullptr) {
        return true;
    }
    if (!cJSON_IsString(v)) {
        snprintf(err, err_len, "%s must be text.", what);
        return false;
    }
    if (strlen(v->valuestring) > max) {
        snprintf(err, err_len, "%s is longer than %u characters.", what, static_cast<unsigned>(max));
        return false;
    }
    snprintf(out, size, "%s", v->valuestring);
    return true;
}

bool take_on(const cJSON *obj, bool &out, const char *what, char *err, size_t err_len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, "on");
    if (v == nullptr) {
        return true;
    }
    if (!cJSON_IsBool(v)) {
        snprintf(err, err_len, "%s: \"on\" must be true or false.", what);
        return false;
    }
    out = cJSON_IsTrue(v);
    return true;
}

} // namespace

// ------------------------------------------------------------------------------------------------

bool notifier_start(void) {
    if (g_started) {
        return true;
    }
    g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    char tail[8];
    device_id_tail(tail, sizeof(tail));
    for (size_t k = 0; k < sizeof(g_device_id) - 1 && tail[k] != '\0'; k++) {
        g_device_id[k] = (tail[k] >= 'A' && tail[k] <= 'Z') ? static_cast<char>(tail[k] - 'A' + 'a') : tail[k];
    }
    rdc::ha::default_device_name(g_device_id, g_device_name, sizeof(g_device_name));
    void *nmem = mem_calloc_ext(1, sizeof(nt::Notifier));
    void *cmem = mem_calloc_ext(1, sizeof(Ctx));
    if (nmem == nullptr || cmem == nullptr) {
        ESP_LOGW(TAG, "no memory for notifications: they stay off");
        free(nmem);
        free(cmem);
        return false;
    }
    g_n = new (nmem) nt::Notifier();
    g_ctx = new (cmem) Ctx();
    g_cfg = load_config();
    // The per-event choices: one text, "+write_failed,-stop" (Filter::to_text).
    char *text = static_cast<char *>(mem_calloc_ext(1, kEventsTextMax + 1));
    if (text != nullptr) {
        char err[160];
        if (store_get_str(kNs, kKeyEvents, text, kEventsTextMax + 1, "") && !g_n->filter().from_text(text, err, sizeof(err))) {
            ESP_LOGW(TAG, "notify/events not usable (%s): the default events are sent", err);
            g_n->filter().reset_all();
        }
        free(text);
    }
    g_n->set_channel(nt::Channel::ntfy, g_cfg.ntfy_on);
    g_n->set_channel(nt::Channel::webhook, g_cfg.webhook_on);
    g_started = true;
    if (xTaskCreateWithCaps(task, "notify", kTaskStack, nullptr, kTaskPriority, &g_task, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(task, "notify", kTaskStack, nullptr, kTaskPriority, &g_task) != pdPASS) {
        ESP_LOGW(TAG, "notify task could not start: notifications stay off");
        g_task = nullptr;
        g_started = false;
        return false;
    }
    ESP_LOGI(TAG, "notifications: ntfy %s, webhook %s, %u event choices", g_cfg.ntfy_on ? "on" : "off",
             g_cfg.webhook_on ? "on" : "off", static_cast<unsigned>(g_n->filter().choice_count()));
    return true;
}

cJSON *notifier_json(bool admin) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON *ntfy = cJSON_AddObjectToObject(o, "ntfy");
    cJSON *wh = cJSON_AddObjectToObject(o, "webhook");
    cJSON *ev = cJSON_AddArrayToObject(o, "events");
    if (!g_started || g_n == nullptr) {
        cJSON_AddStringToObject(o, "error", "Notifications are not running (see the boot log).");
        return o;
    }
    const int64_t now = time_ms_since_boot();
    lock();
    const Config c = g_cfg;
    cJSON_AddBoolToObject(ntfy, "on", c.ntfy_on);
    cJSON_AddStringToObject(ntfy, "server", c.ntfy_server);
    // The ntfy topic and the webhook address work like passwords (anyone who knows a topic on
    // ntfy.sh can read it; a Home Assistant webhook id is its only key): admin only.
    if (admin) {
        cJSON_AddStringToObject(ntfy, "topic", c.ntfy_topic);
    } else {
        cJSON_AddNullToObject(ntfy, "topic");
    }
    cJSON_AddBoolToObject(ntfy, "topic_set", c.ntfy_topic[0] != '\0');
    cJSON_AddBoolToObject(ntfy, "token_set", c.ntfy_token[0] != '\0');
    add_counts(ntfy, nt::Channel::ntfy, now);
    cJSON_AddBoolToObject(wh, "on", c.webhook_on);
    if (admin) {
        cJSON_AddStringToObject(wh, "url", c.webhook_url);
    } else {
        cJSON_AddNullToObject(wh, "url");
    }
    cJSON_AddBoolToObject(wh, "url_set", c.webhook_url[0] != '\0');
    cJSON_AddBoolToObject(wh, "secret_set", c.webhook_secret[0] != '\0');
    add_counts(wh, nt::Channel::webhook, now);
    for (size_t k = 0; k < nt::known_event_count(); k++) {
        const nt::KnownEvent &e = nt::known_event(k);
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", e.name);
        cJSON_AddStringToObject(it, "title", e.title);
        cJSON_AddStringToObject(it, "level", rdc::event_level_name(e.level));
        cJSON_AddBoolToObject(it, "default", nt::default_on(e.name, e.level));
        cJSON_AddBoolToObject(it, "on", g_n->filter().wants(e.name, e.level));
        cJSON_AddItemToArray(ev, it);
    }
    unlock();
    mqtt_brief_t mb;
    mqtt_brief(&mb);
    cJSON *m = cJSON_AddObjectToObject(o, "mqtt");
    cJSON_AddBoolToObject(m, "enabled", mb.enabled);
    cJSON_AddBoolToObject(m, "connected", mb.connected);
    cJSON_AddStringToObject(m, "topic", mb.event_topic);
    cJSON_AddStringToObject(o, "device", g_device_name);
    return o;
}

cJSON *notifier_backup_json(bool admin) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr || !g_started) {
        return o;
    }
    // The choices that differ from the defaults, as PUT /api/notify takes them.
    ext_ptr<nt::Filter> f = ext_new<nt::Filter>();
    lock();
    const Config c = g_cfg;
    if (f) {
        *f = g_n->filter();
    }
    unlock();
    // Without admin the topic and the address are left out, and so is "on": a channel restored
    // without them could not work (the restore keeps what the controller has).
    cJSON *ntfy = cJSON_AddObjectToObject(o, "ntfy");
    if (admin) {
        cJSON_AddBoolToObject(ntfy, "on", c.ntfy_on);
    }
    cJSON_AddStringToObject(ntfy, "server", c.ntfy_server);
    if (admin) {
        cJSON_AddStringToObject(ntfy, "topic", c.ntfy_topic);
    }
    cJSON *wh = cJSON_AddObjectToObject(o, "webhook");
    if (admin) {
        cJSON_AddBoolToObject(wh, "on", c.webhook_on);
        cJSON_AddStringToObject(wh, "url", c.webhook_url);
    }
    cJSON *ev = cJSON_AddObjectToObject(o, "events");
    if (f) {
        for (size_t k = 0; k < nt::known_event_count(); k++) {
            const nt::KnownEvent &e = nt::known_event(k);
            // Every event with its effective choice (a default too), so a restore brings back
            // exactly this selection: PUT turns a value equal to the default back into "default".
            const std::optional<bool> ch = f->choice(e.name);
            cJSON_AddBoolToObject(ev, e.name, ch ? *ch : nt::default_on(e.name, e.level));
        }
    }
    return o;
}

int notifier_put(const cJSON *body, char *err, size_t err_len) {
    if (!g_started || g_n == nullptr) {
        snprintf(err, err_len, "Notifications are not running (see the boot log).");
        return 409;
    }
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "Send a JSON object.");
        return 422;
    }
    static const char *const kTop[] = {"ntfy", "webhook", "events"};
    if (!only_keys(body, kTop, 3, "", err, err_len)) {
        return 422;
    }
    ext_ptr<nt::Filter> filter = ext_new<nt::Filter>();
    ext_ptr<Config> cp = ext_new<Config>();
    if (!filter || !cp) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    lock();
    const Config before = g_cfg;
    *filter = g_n->filter();
    unlock();
    Config &c = *cp;
    c = before;
    bool token_given = false, secret_given = false, given = false;
    const cJSON *ntfy = cJSON_GetObjectItemCaseSensitive(body, "ntfy");
    if (ntfy != nullptr) {
        static const char *const kKeys[] = {"on", "server", "topic", "token"};
        if (!cJSON_IsObject(ntfy)) {
            snprintf(err, err_len, "\"ntfy\" must be an object.");
            return 422;
        }
        if (!only_keys(ntfy, kKeys, 4, "ntfy", err, err_len) || !take_on(ntfy, c.ntfy_on, "ntfy", err, err_len) ||
            !take_text(ntfy, "server", c.ntfy_server, sizeof(c.ntfy_server), kServerMax, "The ntfy server", given, err, err_len) ||
            !take_text(ntfy, "topic", c.ntfy_topic, sizeof(c.ntfy_topic), kTopicMax, "The ntfy topic", given, err, err_len) ||
            !take_text(ntfy, "token", c.ntfy_token, sizeof(c.ntfy_token), kTokenMax, "The ntfy access token", token_given,
                       err, err_len)) {
            return 422;
        }
        if (c.ntfy_server[0] == '\0') {
            snprintf(c.ntfy_server, sizeof(c.ntfy_server), "%s", kDefaultServer);
        }
    }
    const cJSON *wh = cJSON_GetObjectItemCaseSensitive(body, "webhook");
    if (wh != nullptr) {
        static const char *const kKeys[] = {"on", "url", "secret"};
        if (!cJSON_IsObject(wh)) {
            snprintf(err, err_len, "\"webhook\" must be an object.");
            return 422;
        }
        if (!only_keys(wh, kKeys, 3, "webhook", err, err_len) || !take_on(wh, c.webhook_on, "webhook", err, err_len) ||
            !take_text(wh, "url", c.webhook_url, sizeof(c.webhook_url), nt::kUrlMax, "The webhook address", given, err,
                       err_len) ||
            !take_text(wh, "secret", c.webhook_secret, sizeof(c.webhook_secret), kSecretMax, "The webhook secret",
                       secret_given, err, err_len)) {
            return 422;
        }
    }
    // The server address is shown without admin, so it never holds credentials, on or off.
    if (!nt::check_ntfy_server_private(c.ntfy_server, err, err_len)) {
        return 422;
    }
    // A channel that is on must work: the core's rules, with its sentences.
    if (c.ntfy_on && !nt::check_ntfy(ntfy_of(c), err, err_len)) {
        return 422;
    }
    if (c.webhook_on && !nt::check_webhook(webhook_of(c), err, err_len)) {
        return 422;
    }
    // The events: {"<name>": true | false | null}; null (or the default) goes back to the default.
    const cJSON *events = cJSON_GetObjectItemCaseSensitive(body, "events");
    bool events_changed = false;
    if (events != nullptr) {
        if (!cJSON_IsObject(events)) {
            snprintf(err, err_len, "\"events\" must be an object such as {\"charge_done\": true, \"stop\": false}.");
            return 422;
        }
        // Two passes: every entry checked and every reset (null or the default) applied first, then
        // the choices that differ. So the room for overrides is checked against the selection asked
        // for, whatever order its entries come in (a restored backup names every event).
        for (int pass = 0; pass < 2; pass++) {
            for (const cJSON *it = events->child; it != nullptr; it = it->next) {
                const nt::KnownEvent *k = nt::find_known_event(it->string);
                if (k == nullptr) {
                    snprintf(err, err_len, "\"%.40s\" is not an event the controller knows.", it->string != nullptr ? it->string : "");
                    return 422;
                }
                if (!cJSON_IsNull(it) && !cJSON_IsBool(it)) {
                    snprintf(err, err_len, "\"%s\" must be true, false or null (the default).", k->name);
                    return 422;
                }
                const bool to_default = cJSON_IsNull(it) || cJSON_IsTrue(it) == nt::default_on(k->name, k->level);
                if (to_default != (pass == 0)) {
                    continue; // the other pass
                }
                const std::optional<bool> was = filter->choice(k->name);
                if (to_default) {
                    filter->reset(k->name);
                } else if (!filter->set(k->name, cJSON_IsTrue(it))) {
                    snprintf(err, err_len, "At most %u events can differ from the defaults.",
                             static_cast<unsigned>(nt::Filter::kMaxOverrides));
                    return 422;
                }
                // Only a real change counts (a restored backup names every event).
                events_changed = events_changed || filter->choice(k->name) != was;
            }
        }
    }
    // Save: the token, the secret, the choices, then the settings. When a later write fails, the
    // earlier ones are put back as they were, so "nothing was changed" is true.
    const bool token_changed = token_given && strcmp(before.ntfy_token, c.ntfy_token) != 0;
    const bool secret_changed = secret_given && strcmp(before.webhook_secret, c.webhook_secret) != 0;
    auto save_token = [](const char *t) { return t[0] != '\0' ? store_set_str(kNs, kKeyToken, t) : store_erase(kNs, kKeyToken); };
    auto save_secret = [](const char *t) { return t[0] != '\0' ? store_set_str(kNs, kKeySecret, t) : store_erase(kNs, kKeySecret); };
    auto save_events = [](const nt::Filter &f) {
        char *text = static_cast<char *>(mem_calloc_ext(1, kEventsTextMax + 1));
        if (text == nullptr) {
            return false;
        }
        f.to_text(text, kEventsTextMax + 1);
        const bool r = text[0] != '\0' ? store_set_str(kNs, kKeyEvents, text) : store_erase(kNs, kKeyEvents);
        free(text);
        return r;
    };
    ext_ptr<nt::Filter> old_filter = ext_new<nt::Filter>();
    if (!old_filter) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    lock();
    *old_filter = g_n->filter();
    unlock();
    bool ok = !token_changed || save_token(c.ntfy_token);
    const bool token_written = token_changed && ok;
    bool secret_written = false, events_written = false;
    if (ok && secret_changed) {
        ok = save_secret(c.webhook_secret);
        secret_written = ok;
    }
    if (ok && events_changed) {
        ok = save_events(*filter);
        events_written = ok;
    }
    if (ok) {
        ok = save_config(c);
    }
    if (!ok) {
        if (token_written) {
            save_token(before.ntfy_token);
        }
        if (secret_written) {
            save_secret(before.webhook_secret);
        }
        if (events_written) {
            save_events(*old_filter);
        }
    }
    if (!ok) {
        snprintf(err, err_len, "The settings could not be saved (NVS); nothing was changed.");
        return 500;
    }
    lock();
    g_cfg = c;
    g_n->filter() = *filter;
    g_n->set_channel(nt::Channel::ntfy, c.ntfy_on);
    g_n->set_channel(nt::Channel::webhook, c.webhook_on);
    if (!c.ntfy_on) {
        g_ch[0] = ChannelStatus{};
    }
    if (!c.webhook_on) {
        g_ch[1] = ChannelStatus{};
    }
    unlock();
    wake();
    // notify_changed: what changed, as a record (no secrets).
    char text[200] = "";
    size_t n = 0;
    auto part = [&](const char *t) {
        if (n < sizeof(text)) {
            n += snprintf(text + n, sizeof(text) - n, "%s%s", n > 0 ? "; " : "", t);
        }
    };
    if (before.ntfy_on != c.ntfy_on) {
        part(c.ntfy_on ? "ntfy on" : "ntfy off");
    } else if (strcmp(before.ntfy_server, c.ntfy_server) != 0 || strcmp(before.ntfy_topic, c.ntfy_topic) != 0) {
        part("ntfy settings changed");
    }
    if (token_changed) {
        part(c.ntfy_token[0] != '\0' ? "ntfy token changed" : "ntfy token removed");
    }
    if (before.webhook_on != c.webhook_on) {
        part(c.webhook_on ? "webhook on" : "webhook off");
    } else if (strcmp(before.webhook_url, c.webhook_url) != 0) {
        part("webhook address changed");
    }
    if (secret_changed) {
        part(c.webhook_secret[0] != '\0' ? "webhook secret changed" : "webhook secret removed");
    }
    if (events_changed) {
        part("the events to send changed");
    }
    if (text[0] != '\0') {
        char sentence[220];
        snprintf(sentence, sizeof(sentence), "Notifications: %s.", text); // "Notifications: ntfy on."
        psu_service_event(PSU_EV_INFO, "notify_changed", sentence);
    }
    return 200;
}

int notifier_test(char *err, size_t err_len) {
    if (!g_started || g_n == nullptr) {
        snprintf(err, err_len, "Notifications are not running (see the boot log).");
        return 409;
    }
    const int64_t now = time_ms_since_boot();
    char utc[32];
    utc_of(now, now, utc, sizeof(utc));
    lock();
    const uint8_t mask = g_n->test(now, utc);
    for (size_t c = 0; c < nt::kChannels; c++) {
        if ((mask & (1u << c)) != 0) {
            g_ch[c].test_error[0] = '\0';
        }
    }
    unlock();
    if (mask == 0) {
        snprintf(err, err_len, "Switch on ntfy or the webhook first: a test goes through every channel that is on.");
        return 409;
    }
    wake();
    return 200;
}
