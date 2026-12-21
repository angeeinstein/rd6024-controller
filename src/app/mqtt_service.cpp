// MQTT and Home Assistant discovery (mqtt_service.h, docs/spec/mqtt-notify.md).
//
// Thread model:
//   - esp-mqtt runs its own task ("mqtt_task", internal RAM: the TLS handshake runs there). Its
//     event handler only copies: the connection state and the error sentence under g_mtx, incoming
//     messages into a small queue; then it wakes our task. It never calls the psu service.
//   - The "mqtt" task owns the client. It builds every payload with the core, publishes, walks the
//     Home Assistant discovery, runs the commands through the psu service as PSU_SRC_MQTT (the same
//     calls as POST /api/output, /api/stop and /api/stop/release) and reconnects with back-off. It
//     never writes flash, so its stack is in PSRAM.
//   - The httpd task (GET/PUT /api/mqtt) reads the published status and hands a new configuration
//     over, both under g_mtx (a few µs); the PUT saves NVS itself (internal stack).

#include "mqtt_service.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "device_id.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ha_discovery.h"
#include "mbedtls/x509_crt.h"
#include "mem.h"
#include "mqtt_client.h" // esp-mqtt (ours is mqtt_service.h: the name mqtt_client.h is taken)
#include "mqtt_commands.h"
#include "mqtt_payloads.h"
#include "mqtt_topics.h"
#include "psu_events.h"
#include "psu_mqtt.h"
#include "psu_service.h"
#include "store.h"
#include "timeutil.h"
#include "version.h"
#include "wifi_manager.h"

// sdkconfig.defaults sets these for esp-mqtt (queued messages sent at up to 50 a second, its outbox
// in PSRAM). A sdkconfig.esp32s3 generated before them keeps the old values, because defaults never
// override a setting that is already there: stop here with the fix rather than build a slow MQTT.
#if !defined(CONFIG_MQTT_USE_CUSTOM_CONFIG) || !defined(CONFIG_MQTT_POLL_READ_TIMEOUT_MS) || \
    CONFIG_MQTT_POLL_READ_TIMEOUT_MS > 20 || !defined(CONFIG_MQTT_OUTBOX_DATA_ON_EXTERNAL_MEMORY)
#error "sdkconfig.esp32s3 is older than the MQTT settings in sdkconfig.defaults. Delete sdkconfig.esp32s3 (it is generated) and build again."
#endif

namespace {

namespace mq = rdc::mqtt;
namespace ha = rdc::ha;

const char *TAG = "mqtt";

// --- fixed numbers (mqtt-notify.md) ---------------------------------------------------------------

constexpr int64_t kBackoffMinMs = 2000;  // reconnect back-off: 2 s, doubled per failure ...
constexpr int64_t kBackoffMaxMs = 60000; // ... up to 60 s
constexpr int64_t kTickMs = 250;         // the state is looked at this often (published by the rules)
constexpr int64_t kBusyTickMs = 20;      // while discovery, events or commands wait
constexpr int64_t kRefusedGapMs = 10000; // mqtt_command_refused: at most one per topic per 10 s
constexpr size_t kRefusedSlots = 4;
constexpr int64_t kEventMaxAgeMs = 5 * 60 * 1000; // older events (after a long disconnect) stay in the log only
constexpr size_t kEventsPerTick = 4;
// Every publish waits in esp-mqtt's outbox (PSRAM: CONFIG_MQTT_OUTBOX_DATA_ON_EXTERNAL_MEMORY) until
// esp-mqtt's task has sent it (QoS 0) or the broker acknowledged it (QoS 1). Discovery (27 configs
// of up to ~1.2 KB) and event bursts are paced so the outbox stays small; the limit is a backstop:
// a publish beyond it fails and is tried again on a later tick.
constexpr int kOutboxPace = 6144;
constexpr uint64_t kOutboxLimit = 16384;
constexpr int64_t kDrainMs = 2000; // before a planned disconnect: the removals reach the broker
constexpr int64_t kRemoveAllMs = 3000; // the whole removal of the discovery, however the broker does
constexpr int64_t kRefusedGlobalGapMs = 2000; // mqtt_command_refused: at most one per 2 s overall
// The broker's own CA certificate (PEM), for a self-signed Mosquitto. A chain of two fits.
constexpr size_t kCaMax = 6144;

// The task never writes flash (NVS is written by the PUT handler), so its stack is in PSRAM. 8 KB:
// the deepest path is a command (psu_service_set_output parses the body and builds the state) and
// the typed view (a SupplyState copy, ~0.6 KB).
constexpr uint32_t kTaskStack = 8192;
constexpr UBaseType_t kTaskPriority = 4; // below httpd (5) and the psu task (10)
// esp-mqtt's own task: its default stack (6 KB, enough for the TLS handshake), our buffers: every
// payload with its topic fits the output buffer in one piece (the charge summary is the largest).
constexpr int kOutBuffer = static_cast<int>(mq::kChargeMax + mq::kTopicBuf + 64);
constexpr int kInBuffer = 1024;

// --- configuration (NVS mqtt/cfg, mqtt/pass, mqtt/ca) -----------------------------------------

struct Config {
    bool enabled = false;
    bool discovery = true;
    bool commands = false;
    char broker[mq::kBrokerMax + 1] = "";
    char user[mq::kUserMax + 1] = "";
    char root[mq::kRootMax + 1] = "";            // "" = the default root
    char prefix[ha::kPrefixMax + 1] = "";        // "" = "homeassistant"
    char password[mq::kPasswordMax + 1] = "";    // secret: never sent back
};

// NVS blob "mqtt/cfg", format 1 (store.h key table). Never change this layout: a new format gets a
// new version and the old one is read for migration.
struct CfgV1 {
    uint8_t enabled;   // 0/1
    uint8_t discovery; // 0/1
    uint8_t commands;  // 0/1
    uint8_t reserved;
    char broker[132]; // NUL-terminated, at most 128 bytes
    char user[68];    // at most 64
    char root[68];    // at most 64; "" = default
    char prefix[68];  // at most 64; "" = default
};
struct CfgBlob {
    static constexpr uint16_t kVersion = 1;
    uint16_t version = kVersion;
    uint16_t size = sizeof(CfgBlob);
    uint32_t crc = 0; // CRC-32 of `data`
    CfgV1 data;
};
static_assert(sizeof(CfgBlob) == 348, "mqtt/cfg v1 is 348 bytes: never change it");
constexpr const char *kNs = "mqtt";
constexpr const char *kKeyCfg = "cfg";
constexpr const char *kKeyPass = "pass";
constexpr const char *kKeyCa = "ca";

template <size_t N, size_t M>
void copy_str(char (&dst)[N], const char (&src)[M]) {
    const size_t n = strnlen(src, (M < N ? M : N) - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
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
        ESP_LOGW(TAG, "mqtt/cfg not usable: MQTT stays off");
        return c;
    }
    c.enabled = b.data.enabled != 0;
    c.discovery = b.data.discovery != 0;
    c.commands = b.data.commands != 0;
    copy_str(c.broker, b.data.broker);
    copy_str(c.user, b.data.user);
    copy_str(c.root, b.data.root);
    copy_str(c.prefix, b.data.prefix);
    store_get_str(kNs, kKeyPass, c.password, sizeof(c.password), "");
    // A stored value that no longer passes the rules (it cannot, but NVS is not trusted) turns MQTT
    // off rather than connecting somewhere unexpected.
    mq::Broker br;
    if ((c.enabled && !mq::parse_broker(c.broker, br, nullptr, 0)) ||
        (c.root[0] != '\0' && !mq::check_root(c.root, nullptr, 0)) ||
        (c.prefix[0] != '\0' && !mq::check_root(c.prefix, nullptr, 0))) {
        ESP_LOGW(TAG, "mqtt/cfg has values out of range: MQTT stays off");
        c.enabled = false;
    }
    return c;
}

bool save_config(const Config &c) {
    CfgBlob b;
    memset(&b.data, 0, sizeof(b.data));
    b.data.enabled = c.enabled ? 1 : 0;
    b.data.discovery = c.discovery ? 1 : 0;
    b.data.commands = c.commands ? 1 : 0;
    copy_str(b.data.broker, c.broker);
    copy_str(b.data.user, c.user);
    copy_str(b.data.root, c.root);
    copy_str(b.data.prefix, c.prefix);
    b.crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data));
    return store_set_blob(kNs, kKeyCfg, &b, sizeof(b));
}

const char *prefix_of(const Config &c) {
    return c.prefix[0] != '\0' ? c.prefix : ha::kDefaultPrefix;
}

// --- the device ---------------------------------------------------------------------------------

struct Ids {
    char device_id[8];                // "1a2b3c"
    char client_id[mq::kClientIdMax + 1];
    char default_root[mq::kRootMax + 1];
};

Ids make_ids() {
    Ids d{};
    char tail[8];
    device_id_tail(tail, sizeof(tail));
    for (size_t k = 0; k < sizeof(d.device_id) && tail[k] != '\0'; k++) {
        const char ch = tail[k];
        d.device_id[k] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    }
    mq::client_id(d.device_id, d.client_id, sizeof(d.client_id));
    mq::default_root(d.device_id, d.default_root, sizeof(d.default_root));
    return d;
}

const char *root_of(const Config &c, const Ids &ids) {
    return c.root[0] != '\0' ? c.root : ids.default_root;
}

// "http://192.168.1.50/" while the controller is on a Wi-Fi network, else "" (left out).
void ui_url(char *out, size_t len) {
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    if (ws.sta_state == WIFI_STA_CONNECTED && ws.ip[0] != '\0') {
        snprintf(out, len, "http://%s/", ws.ip);
    } else if (len > 0) {
        out[0] = '\0';
    }
}

bool wifi_up() {
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    return ws.sta_state == WIFI_STA_CONNECTED;
}

// --- shared with the httpd task and esp-mqtt's handler (under g_mtx) -------------------------------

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
    char text[256] = "MQTT is off.";
    int64_t since_ms = -1; // connected since (ms since boot)
    uint32_t published = 0;
    uint32_t commands = 0;
    uint32_t refused = 0;
    uint32_t connects = 0;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
Config g_cfg;            // in force (or about to be) and the base of a PUT
bool g_cfg_pending = false;
char *g_ca = nullptr;    // PSRAM, kCaMax + 1: the broker's CA certificate (PEM) or ""
uint32_t g_ca_gen = 0;   // bumped when it changes
Status g_status;
Ids g_ids;
TaskHandle_t g_task = nullptr;
bool g_started = false;

// From esp-mqtt's handler (under g_mtx): CONNECTED and DISCONNECTED in the order they came, so the
// task replays them in order (a connect and a loss within one tick must end as "not connected",
// or nothing would ever reconnect: esp-mqtt's own reconnect is off). A full list drops the oldest.
enum class ConnEv : uint8_t { connected, disconnected };
constexpr size_t kConnEvMax = 8;
ConnEv g_conn_ev[kConnEvMax];
size_t g_conn_ev_count = 0;
char g_ev_error[160] = "";       // the last error's sentence since the last connect

// From esp-mqtt's handler, lock-free.
std::atomic<uint32_t> g_stops{0};           // STOPs run by the handler (counted as commands)
std::atomic<bool> g_retained_stop{false};   // one of them came from a retained message
std::atomic<bool> g_sub_failed{false};      // the broker refused the subscription to set/+

void lock() {
    xSemaphoreTake(g_mtx, portMAX_DELAY);
}
void unlock() {
    xSemaphoreGive(g_mtx);
}

// Incoming messages: copied by the handler, taken by the task. A full queue drops the message
// (counted as refused): a broker flood cannot grow anything.
constexpr size_t kInTopicMax = 112;
constexpr size_t kInPayloadMax = 32; // longer payloads are passed as their first 32 bytes: every
                                     // accepted command is shorter, and STOP takes anything
struct Incoming {
    int64_t t_ms; // when it arrived (ms since boot): a command that waited too long is refused
    uint32_t stop_seq; // psu_service_stop_seq() on arrival: a STOP since then wins over it
    uint16_t topic_len;
    uint16_t len;
    bool retained;
    char topic[kInTopicMax];
    uint8_t payload[kInPayloadMax];
};
constexpr size_t kInQueue = 8;
StaticQueue_t g_in_q_buf;
EXT_RAM_BSS_ATTR uint8_t g_in_q_storage[kInQueue * sizeof(Incoming)];
QueueHandle_t g_in_q = nullptr;
std::atomic<uint32_t> g_in_dropped{0};

// --- the task's own state (PSRAM) -----------------------------------------------------------------

struct RefusedSlot {
    char topic[48];
    int64_t next_ms;
    uint32_t quiet; // refused since the last event
    uint32_t used;
};

// What esp-mqtt's handler needs of the client it serves, set in create_client() before the client
// starts and left alone until it is destroyed (the handler's argument).
struct HandlerCtx {
    char stop_topic[mq::kTopicBuf] = ""; // "<root>/set/stop": STOP runs in the handler itself
    size_t stop_len = 0;
    std::atomic<int> set_sub_id{-1};     // the message id of the set/+ subscription
};

struct Ctx {
    HandlerCtx hctx;
    Config cfg;                 // in force
    char *ca = nullptr;         // the client's copy (esp-mqtt keeps the pointer): kCaMax + 1
    uint32_t ca_gen = 0;
    esp_mqtt_client_handle_t client = nullptr;
    bool client_started = false;
    bool connected = false;
    bool was_connected = false; // since the client was created: a loss is mqtt_disconnected
    bool failure_told = false;  // mqtt_failed once per series of failed attempts
    int64_t backoff_ms = kBackoffMinMs;
    int64_t reconnect_at_ms = -1; // the next attempt; -1: none due (one is on its way)
    char root[mq::kRootMax + 1] = "";
    char t_status[mq::kTopicBuf] = "", t_state[mq::kTopicBuf] = "", t_charge[mq::kTopicBuf] = "",
         t_run[mq::kTopicBuf] = "", t_rec[mq::kTopicBuf] = "", t_event[mq::kTopicBuf] = "",
         t_set_all[mq::kTopicBuf] = "";
    char t_ha_status[ha::kPrefixMax + 8] = ""; // subscribed "<prefix>/status", "" for none
    mq::PublishTimer state_timer{mq::kStateRule};
    mq::PublishTimer charge_timer{mq::kSummaryRule};
    mq::PublishTimer run_timer{mq::kSummaryRule};
    mq::PublishTimer rec_timer{mq::kSummaryRule};
    // Discovery: walked one entity at a time (paced by the outbox) whenever the digest changes.
    bool disc_walking = false;
    size_t disc_next = 0;
    uint32_t disc_digest = 0;      // of the walk under way, or the last finished one
    bool disc_done = false;        // the last walk finished with disc_digest
    uint32_t ev_cursor = 0;
    RefusedSlot refused[kRefusedSlots] = {};
    uint32_t refused_use = 0;
    int64_t refused_next_ms = 0;   // the next mqtt_command_refused at all (global limit)
    uint32_t refused_quiet = 0;    // refusals held back by the global limit since the last event
    PsuMqttView view;
    char ui[64] = "";
    char buf[mq::kChargeMax];      // the largest payload
    char topic[ha::kConfigTopicMax + 1];
    rdc::Event evs[kEventsPerTick];
};
Ctx *g_ctx = nullptr;

void set_status(ConnState s, const char *text) {
    lock();
    g_status.state = s;
    snprintf(g_status.text, sizeof(g_status.text), "%s", text);
    if (s != ConnState::connected) {
        g_status.since_ms = -1;
    }
    unlock();
}

void count(uint32_t Status::*field) {
    lock();
    g_status.*field += 1;
    unlock();
}

// --- esp-mqtt's handler (its task) ------------------------------------------------------------------

// A plain sentence for an esp-mqtt error.
void error_sentence(const esp_mqtt_error_codes_t *e, char *out, size_t len) {
    if (e == nullptr) {
        snprintf(out, len, "The connection to the broker failed.");
        return;
    }
    if (e->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        switch (e->connect_return_code) {
            case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
                snprintf(out, len, "The broker refused the user name or the password.");
                return;
            case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
                snprintf(out, len, "The broker refused the connection: not authorized (check the user name and the password).");
                return;
            case MQTT_CONNECTION_REFUSE_ID_REJECTED:
                snprintf(out, len, "The broker refused the client id.");
                return;
            case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
                snprintf(out, len, "The broker says it is not available.");
                return;
            case MQTT_CONNECTION_REFUSE_PROTOCOL:
                snprintf(out, len, "The broker refused the protocol version (MQTT 3.1.1).");
                return;
            default:
                snprintf(out, len, "The broker refused the connection (code %d).", static_cast<int>(e->connect_return_code));
                return;
        }
    }
    if (e->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        switch (e->esp_tls_last_esp_err) {
            case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME:
                snprintf(out, len, "The broker's host name could not be found.");
                return;
            case ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST:
                snprintf(out, len, "The broker could not be reached: nothing answers at that address and port.");
                return;
            case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT:
                snprintf(out, len, "The broker did not answer in time.");
                return;
            case ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED:
                if (e->esp_tls_cert_verify_flags != 0) {
                    snprintf(out, len,
                             "TLS failed: the broker's certificate was not accepted (paste the broker's CA certificate "
                             "for a self-signed one, and check the host name).");
                } else {
                    snprintf(out, len, "TLS failed: the handshake with the broker did not succeed (is it a TLS port?).");
                }
                return;
            default:
                break;
        }
        if (e->esp_transport_sock_errno != 0) {
            snprintf(out, len, "The connection to the broker failed (%s).", strerror(e->esp_transport_sock_errno));
        } else {
            snprintf(out, len, "The connection to the broker failed (%s).", esp_err_to_name(e->esp_tls_last_esp_err));
        }
        return;
    }
    snprintf(out, len, "The connection to the broker failed.");
}

void push_conn_ev(ConnEv ev) {
    lock();
    if (g_conn_ev_count == kConnEvMax) {
        memmove(g_conn_ev, g_conn_ev + 1, sizeof(g_conn_ev[0]) * (kConnEvMax - 1));
        g_conn_ev_count--;
    }
    g_conn_ev[g_conn_ev_count++] = ev;
    if (ev == ConnEv::connected) {
        g_ev_error[0] = '\0';
    }
    unlock();
}

void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)base;
    const HandlerCtx *h = static_cast<const HandlerCtx *>(arg);
    const esp_mqtt_event_handle_t e = static_cast<esp_mqtt_event_handle_t>(data);
    switch (static_cast<esp_mqtt_event_id_t>(id)) {
        case MQTT_EVENT_CONNECTED:
            push_conn_ev(ConnEv::connected);
            break;
        case MQTT_EVENT_DISCONNECTED:
            push_conn_ev(ConnEv::disconnected);
            break;
        case MQTT_EVENT_SUBSCRIBED:
            if (h != nullptr && e->msg_id == h->set_sub_id.load() && e->error_handle != nullptr &&
                e->error_handle->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED) {
                g_sub_failed.store(true);
                break;
            }
            return;
        case MQTT_EVENT_ERROR: {
            char text[160];
            error_sentence(e->error_handle, text, sizeof(text));
            lock();
            snprintf(g_ev_error, sizeof(g_ev_error), "%s", text);
            unlock();
            break;
        }
        case MQTT_EVENT_DATA: {
            if (e->current_data_offset != 0) {
                return; // the rest of a long message: its start was taken (or dropped)
            }
            // STOP runs here, at once: never behind a full queue, a busy task or a change of the
            // settings (STOP always works). psu_service_stop() is lock-free (atomics and a wake).
            // Any payload, retained or not, commands on or off (core/mqtt_commands.h).
            if (h != nullptr && h->stop_len > 0 && e->topic_len > 0 &&
                static_cast<size_t>(e->topic_len) == h->stop_len && memcmp(e->topic, h->stop_topic, h->stop_len) == 0) {
                psu_service_stop(PSU_SRC_MQTT);
                g_stops.fetch_add(1);
                if (e->retain) {
                    g_retained_stop.store(true);
                }
                break;
            }
            Incoming in;
            in.t_ms = time_ms_since_boot();
            in.stop_seq = psu_service_stop_seq();
            const size_t tl = e->topic_len > 0 ? static_cast<size_t>(e->topic_len) : 0;
            in.topic_len = static_cast<uint16_t>(tl < kInTopicMax ? tl : kInTopicMax);
            memcpy(in.topic, e->topic, in.topic_len);
            const size_t total = e->total_data_len > 0 ? static_cast<size_t>(e->total_data_len) : 0;
            const size_t have = e->data_len > 0 ? static_cast<size_t>(e->data_len) : 0;
            const size_t take = have < kInPayloadMax ? have : kInPayloadMax;
            memcpy(in.payload, e->data, take);
            in.len = static_cast<uint16_t>(total < kInPayloadMax ? (have < total ? have : total) : kInPayloadMax);
            in.retained = e->retain;
            if (g_in_q == nullptr || xQueueSend(g_in_q, &in, 0) != pdTRUE) {
                g_in_dropped.fetch_add(1);
            }
            break;
        }
        default:
            return;
    }
    TaskHandle_t t = g_task;
    if (t != nullptr) {
        xTaskNotifyGive(t);
    }
}

// --- the client -------------------------------------------------------------------------------------

void make_topics(Ctx &x) {
    snprintf(x.root, sizeof(x.root), "%s", root_of(x.cfg, g_ids));
    mq::topic(x.root, mq::Topic::status, x.t_status, sizeof(x.t_status));
    mq::topic(x.root, mq::Topic::state, x.t_state, sizeof(x.t_state));
    mq::topic(x.root, mq::Topic::charge, x.t_charge, sizeof(x.t_charge));
    mq::topic(x.root, mq::Topic::run, x.t_run, sizeof(x.t_run));
    mq::topic(x.root, mq::Topic::recording, x.t_rec, sizeof(x.t_rec));
    mq::topic(x.root, mq::Topic::event, x.t_event, sizeof(x.t_event));
    mq::topic(x.root, mq::Topic::set_all, x.t_set_all, sizeof(x.t_set_all));
}

void destroy_client(Ctx &x) {
    if (x.client != nullptr) {
        esp_mqtt_client_destroy(x.client); // stops its task; sends DISCONNECT when connected
        x.client = nullptr;
    }
    x.client_started = false;
    x.connected = false;
    lock();
    g_conn_ev_count = 0;
    unlock();
    // Messages still queued are taken on the next tick (STOP never waits in the queue: it ran in
    // the handler).
}

bool create_client(Ctx &x) {
    mq::Broker br;
    char err[160];
    if (!mq::parse_broker(x.cfg.broker, br, err, sizeof(err))) {
        set_status(ConnState::error, err);
        return false;
    }
    make_topics(x);
    esp_mqtt_client_config_t c = {};
    c.broker.address.hostname = br.host.data();
    c.broker.address.port = br.port;
    c.broker.address.transport = br.tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP;
    if (br.tls) {
        if (x.ca != nullptr && x.ca[0] != '\0') {
            c.broker.verification.certificate = x.ca;
            c.broker.verification.certificate_len = strlen(x.ca) + 1;
        } else {
            c.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
        }
    }
    c.credentials.client_id = g_ids.client_id;
    if (x.cfg.user[0] != '\0') {
        c.credentials.username = x.cfg.user;
    }
    if (x.cfg.password[0] != '\0') {
        c.credentials.authentication.password = x.cfg.password;
    }
    c.session.last_will.topic = x.t_status;
    c.session.last_will.msg = "offline";
    c.session.last_will.msg_len = 7;
    c.session.last_will.qos = 1;
    c.session.last_will.retain = 1;
    c.session.disable_clean_session = false; // clean session: no command waits at the broker
    c.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
    c.network.disable_auto_reconnect = true; // our back-off: 2 s to 60 s
    c.network.timeout_ms = 10000;
    c.buffer.size = kInBuffer;
    c.buffer.out_size = kOutBuffer;
    c.outbox.limit = kOutboxLimit;
    x.client = esp_mqtt_client_init(&c);
    if (x.client == nullptr) {
        set_status(ConnState::error, "Out of memory for the MQTT client.");
        return false;
    }
    // The handler's view of this client: its STOP topic (it runs STOP itself) and, once subscribed,
    // the id of the set/+ subscription. Set before the client starts; no handler runs before.
    mq::topic(x.root, mq::Topic::set_stop, x.hctx.stop_topic, sizeof(x.hctx.stop_topic));
    x.hctx.stop_len = strlen(x.hctx.stop_topic);
    x.hctx.set_sub_id.store(-1);
    g_sub_failed.store(false);
    esp_mqtt_client_register_event(x.client, MQTT_EVENT_ANY, on_mqtt_event, &x.hctx);
    x.client_started = false;
    x.connected = false;
    x.was_connected = false;
    x.failure_told = false;
    x.backoff_ms = kBackoffMinMs;
    x.reconnect_at_ms = -1;
    x.t_ha_status[0] = '\0';
    return true;
}

// A publish; < 0 when it was not taken (not connected, the outbox is full). Never blocks on the
// network: the message goes into esp-mqtt's outbox (store = true, also for QoS 0) and esp-mqtt's
// task sends it, so a stalled socket cannot hold this task (and its commands) for the 10 s network
// timeout. An empty message (len 0) is sent as data nullptr: esp-mqtt takes data with len 0 as a
// C string and would send whatever the buffer still held (an old config instead of a removal).
int publish(Ctx &x, const char *topic, const char *data, size_t len, int qos, bool retain) {
    if (x.client == nullptr || !x.connected) {
        return -1;
    }
    if (len == 0) {
        data = nullptr;
    }
    const int r = esp_mqtt_client_enqueue(x.client, topic, data, static_cast<int>(len), qos, retain ? 1 : 0, true);
    if (r >= 0) {
        count(&Status::published);
    }
    return r;
}

// Still connected, as far as esp-mqtt's handler has said (a loss not yet replayed counts).
bool still_connected(const Ctx &x) {
    if (!x.connected) {
        return false;
    }
    lock();
    const bool lost = g_conn_ev_count > 0 && g_conn_ev[g_conn_ev_count - 1] == ConnEv::disconnected;
    unlock();
    return !lost;
}

bool outbox_has_room(Ctx &x) {
    return x.client != nullptr && esp_mqtt_client_get_outbox_size(x.client) < kOutboxPace;
}

// Waits (up to ms) until the broker acknowledged what waits in the outbox.
void drain(Ctx &x, int64_t ms) {
    const int64_t end = time_ms_since_boot() + ms;
    while (x.client != nullptr && still_connected(x) && esp_mqtt_client_get_outbox_size(x.client) > 0 &&
           time_ms_since_boot() < end) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void event(psu_event_level_t level, const char *name, const char *text) {
    psu_service_event(level, name, text);
}

// --- Home Assistant discovery ------------------------------------------------------------------------

struct DiscoveryInput {
    ha::Device dev;
    ha::Options opt;
};

DiscoveryInput discovery_input(const Ctx &x, const Config &c, const char *root) {
    DiscoveryInput d;
    d.dev.device_id = g_ids.device_id;
    d.dev.model = x.view.model[0] != '\0' ? x.view.model : nullptr;
    d.dev.sw_version = FIRMWARE_VERSION;
    d.dev.hw_version = x.view.supply_fw[0] != '\0' ? x.view.supply_fw : nullptr;
    d.dev.configuration_url = x.ui[0] != '\0' ? x.ui : nullptr;
    d.opt.prefix = prefix_of(c);
    d.opt.root = root;
    d.opt.commands = c.commands;
    d.opt.limits = x.view.state.limits;
    d.opt.v_step = x.view.v_step;
    d.opt.i_step = x.view.i_step;
    return d;
}

// Publishes the next configs of the walk (or their removal), paced by the outbox.
void discovery_step(Ctx &x) {
    const DiscoveryInput d = discovery_input(x, x.cfg, x.root);
    const uint32_t digest = ha::discovery_digest(d.dev, d.opt);
    if (!x.disc_walking && (!x.disc_done || digest != x.disc_digest)) {
        x.disc_walking = true; // something the configs depend on changed: all of them again
        x.disc_next = 0;
    }
    if (x.disc_walking && digest != x.disc_digest) {
        x.disc_digest = digest; // changed during the walk: start over with the new one
        x.disc_next = 0;
    }
    while (x.disc_walking && x.disc_next < ha::kEntityCount && outbox_has_room(x)) {
        const ha::Entity e = ha::entity_at(x.disc_next);
        if (!ha::config_topic(e, d.dev, d.opt, x.topic, sizeof(x.topic))) {
            x.disc_next++; // cannot be (a valid id and prefix), but never loop on it
            continue;
        }
        // ha::plan decides: a config, a removal (an empty retained message, never a payload), or
        // nothing when the config did not build (the broker keeps the last one).
        const ha::Plan pl = ha::plan(e, d.dev, d.opt, x.buf, sizeof(x.buf));
        int r = 0;
        switch (pl.action) {
            case ha::Action::publish: r = publish(x, x.topic, x.buf, pl.len, 1, true); break;
            case ha::Action::remove: r = publish(x, x.topic, nullptr, 0, 1, true); break;
            case ha::Action::skip:
                ESP_LOGW(TAG, "discovery config for %s did not build", ha::entity_info(e).object);
                break;
        }
        if (r < 0) {
            return; // the outbox is full or the connection went: on a later tick
        }
        x.disc_next++;
    }
    if (x.disc_walking && x.disc_next >= ha::kEntityCount) {
        x.disc_walking = false;
        x.disc_done = true;
    }
}

// Every config removed (an empty retained message each), with the settings `c` had: discovery or
// MQTT switched off, or the prefix moved. Blocking, paced by the outbox, at most kRemoveAllMs in
// all, and it stops as soon as the connection is gone.
void discovery_remove_all(Ctx &x, const Config &c) {
    const DiscoveryInput d = discovery_input(x, c, x.root);
    const int64_t end = time_ms_since_boot() + kRemoveAllMs;
    for (size_t k = 0; k < ha::kEntityCount && still_connected(x) && time_ms_since_boot() < end; k++) {
        if (!ha::config_topic(ha::entity_at(k), d.dev, d.opt, x.topic, sizeof(x.topic))) {
            continue;
        }
        while (!outbox_has_room(x) && still_connected(x) && time_ms_since_boot() < end) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        publish(x, x.topic, nullptr, 0, 1, true);
    }
    x.disc_walking = false;
    x.disc_done = false;
}

void subscribe_ha_status(Ctx &x) {
    char want[sizeof(x.t_ha_status)] = "";
    if (x.cfg.discovery) {
        ha::status_topic(prefix_of(x.cfg), want, sizeof(want));
    }
    if (strcmp(want, x.t_ha_status) == 0) {
        return;
    }
    if (x.t_ha_status[0] != '\0') {
        esp_mqtt_client_unsubscribe(x.client, x.t_ha_status);
    }
    x.t_ha_status[0] = '\0';
    if (want[0] != '\0' && esp_mqtt_client_subscribe_single(x.client, want, 1) >= 0) {
        snprintf(x.t_ha_status, sizeof(x.t_ha_status), "%s", want);
    }
}

// --- commands ---------------------------------------------------------------------------------------

// mqtt_command_refused, at most once per topic per 10 s; the refusals in between are counted and
// named in the next event. A broker flood cannot flood the event ring.
void refused_event(Ctx &x, const char *topic, size_t topic_len, const char *sentence, int64_t now) {
    count(&Status::refused);
    // The topic after the root ("set/output"), or the whole topic.
    const size_t rl = strlen(x.root);
    const char *t = topic;
    size_t tl = topic_len;
    if (tl > rl + 1 && strncmp(topic, x.root, rl) == 0 && topic[rl] == '/') {
        t += rl + 1;
        tl -= rl + 1;
    }
    char key[48];
    snprintf(key, sizeof(key), "%.*s", static_cast<int>(tl), t);
    RefusedSlot *slot = &x.refused[0];
    for (RefusedSlot &s : x.refused) {
        if (s.used != 0 && strcmp(s.topic, key) == 0) {
            slot = &s;
            break;
        }
        if (s.used < slot->used) {
            slot = &s;
        }
    }
    if (strcmp(slot->topic, key) != 0 || slot->used == 0) {
        *slot = RefusedSlot{};
        snprintf(slot->topic, sizeof(slot->topic), "%s", key);
        slot->next_ms = now;
    }
    slot->used = ++x.refused_use;
    if (now < slot->next_ms) {
        slot->quiet++;
        return;
    }
    // And at most one event every 2 s in all: topics that change every time cannot get past the
    // per-topic rule by taking new slots.
    if (now < x.refused_next_ms) {
        x.refused_quiet++;
        return;
    }
    char more[80] = "";
    if (slot->quiet > 0 || x.refused_quiet > 0) {
        snprintf(more, sizeof(more), " (%lu more refused since the last such event.)",
                 static_cast<unsigned long>(slot->quiet + x.refused_quiet));
    }
    char text[200];
    snprintf(text, sizeof(text), "%s%s", sentence, more);
    slot->quiet = 0;
    x.refused_quiet = 0;
    slot->next_ms = now + kRefusedGapMs;
    x.refused_next_ms = now + kRefusedGlobalGapMs;
    event(PSU_EV_WARNING, "mqtt_command_refused", text);
}

void run_command(const mq::Command &cmd) {
    switch (cmd.kind) {
        case mq::CommandKind::stop:
            psu_service_stop(PSU_SRC_MQTT); // lock-free: STOP never waits
            return;
        case mq::CommandKind::stop_release: {
            char err[160] = "";
            psu_service_stop_release(PSU_SRC_MQTT, err, sizeof(err));
            return;
        }
        default:
            break;
    }
    // The same request as POST /api/output: the guard checks it as manual control; a refusal raises
    // setpoint_refused, which goes out on <root>/event.
    const rdc::Setpoints sp = mq::to_setpoints(cmd);
    char body[96];
    size_t n = snprintf(body, sizeof(body), "{");
    if (sp.v_set) {
        n += snprintf(body + n, sizeof(body) - n, "\"v_set\":%.7g,", static_cast<double>(*sp.v_set));
    }
    if (sp.i_set && n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - n, "\"i_set\":%.7g,", static_cast<double>(*sp.i_set));
    }
    if (sp.on && n < sizeof(body)) {
        n += snprintf(body + n, sizeof(body) - n, "\"on\":%s,", *sp.on ? "true" : "false");
    }
    if (n <= 1 || n >= sizeof(body)) {
        return;
    }
    body[n - 1] = '}'; // the last comma
    char resp[24];     // the state does not fit: the service then answers {"ok":true}, enough here
    char err[160] = "";
    psu_service_set_output(PSU_SRC_MQTT, body, resp, sizeof(resp), err, sizeof(err));
}

// Takes the incoming messages: Home Assistant's birth, commands. Returns true when one was taken.
// Also while the connection is down or being replaced: every message that arrived came from the
// broker on our subscription, and a STOP among them must run (STOP always works).
bool take_incoming(Ctx &x, int64_t now) {
    bool any = false;
    Incoming in;
    while (xQueueReceive(g_in_q, &in, 0) == pdTRUE) {
        any = true;
        if (x.connected && x.cfg.discovery && !in.retained &&
            ha::is_birth(prefix_of(x.cfg), in.topic, in.topic_len, in.payload, in.len)) {
            // Home Assistant restarted: the configs and the state again. (A retained "online" comes
            // with every subscription and is no restart: the connect already published everything.)
            x.disc_done = false;
            x.state_timer.reset();
            x.charge_timer.reset();
            x.run_timer.reset();
            x.rec_timer.reset();
            continue;
        }
        // The core's rules, then its age rule (output ON, v_set, i_set and stop_release that waited
        // over 2 s are not run late), then its STOP rule (none of them runs after a STOP that came
        // after it: STOP runs at once in the handler, so a queued release must not undo it). Output
        // OFF and STOP always run.
        const mq::CommandResult r = mq::check_stop_order(
            mq::check_age(mq::parse_command(x.root, in.topic, in.topic_len, in.payload, in.len, in.retained,
                                            x.cfg.commands),
                          now - in.t_ms),
            psu_service_stop_seq() != in.stop_seq);
        if (r.status == mq::CommandStatus::not_ours) {
            continue;
        }
        if (!r.ok()) {
            refused_event(x, in.topic, in.topic_len, r.text(), now);
            continue;
        }
        count(&Status::commands);
        run_command(r.command);
        if (in.retained && r.command.kind == mq::CommandKind::output_off) {
            event(PSU_EV_WARNING, "mqtt_retained",
                  "Output off from a retained MQTT message (set/output OFF): it repeats at every connect. "
                  "To clear it, publish an empty retained message to that topic.");
        }
        // the result shows in the next state at once (a major field) or by the rules
    }
    // STOPs the handler ran (they never wait in the queue).
    const uint32_t stops = g_stops.exchange(0);
    if (stops > 0) {
        lock();
        g_status.commands += stops;
        unlock();
    }
    if (g_retained_stop.exchange(false)) {
        event(PSU_EV_WARNING, "mqtt_retained",
              "STOP from a retained MQTT message (set/stop): it repeats at every connect. To clear it, "
              "publish an empty retained message to that topic (that presses STOP once more).");
    }
    const uint32_t dropped = g_in_dropped.exchange(0);
    if (dropped > 0) {
        char text[120];
        snprintf(text, sizeof(text), "%lu MQTT messages arrived faster than they could be handled and were ignored.",
                 static_cast<unsigned long>(dropped));
        refused_event(x, "(flood)", 7, text, now);
    }
    return any;
}

// --- publishing -----------------------------------------------------------------------------------

void publish_if_due(Ctx &x, mq::PublishTimer &timer, const char *topic, size_t n, uint32_t major, int64_t now) {
    if (n == 0) {
        return; // did not fit: cannot be (the core's sizes), but never publish half a payload
    }
    const uint32_t digest = mq::payload_digest(x.buf, n);
    if (!timer.due(now, digest, major)) {
        return;
    }
    if (publish(x, topic, x.buf, n, 0, true) >= 0) {
        timer.published(now, digest, major);
    }
}

void publish_payloads(Ctx &x, int64_t now) {
    size_t n = mq::build_state(x.view.state, x.buf, mq::kStateMax);
    publish_if_due(x, x.state_timer, x.t_state, n, mq::state_major(x.view.state), now);
    n = mq::build_charge(x.view.charge, x.buf, mq::kChargeMax);
    publish_if_due(x, x.charge_timer, x.t_charge, n, mq::charge_major(x.view.charge), now);
    n = mq::build_run(x.view.run, x.buf, mq::kRunMax);
    publish_if_due(x, x.run_timer, x.t_run, n, mq::run_major(x.view.run), now);
    n = mq::build_recording(x.view.recording, x.buf, mq::kRecordingMax);
    publish_if_due(x, x.rec_timer, x.t_rec, n, mq::recording_major(x.view.recording), now);
}

// Every event to <root>/event (QoS 1, not retained), oldest first. Returns true when more wait.
bool publish_events(Ctx &x, int64_t now) {
    uint32_t last = 0;
    const size_t n = psu_service_events_since(x.ev_cursor, x.evs, kEventsPerTick, &last);
    const int64_t unix_now = time_unix_ms();
    for (size_t k = 0; k < n; k++) {
        const rdc::Event &e = x.evs[k];
        if (now - e.t_ms > kEventMaxAgeMs) {
            x.ev_cursor = e.id; // from before a long disconnect: in the event log only
            continue;
        }
        if (!outbox_has_room(x)) {
            return true;
        }
        char utc[32] = "";
        const bool have_utc = unix_now > 0 && time_format_iso(unix_now - (now - e.t_ms), utc, sizeof(utc));
        const size_t len = mq::build_event(e, have_utc ? utc : nullptr, x.buf, mq::kEventMax);
        if (len > 0 && publish(x, x.t_event, x.buf, len, 1, false) < 0) {
            return true; // on a later tick
        }
        x.ev_cursor = e.id;
    }
    return n == kEventsPerTick;
}

// The broker refused the subscription to <root>/set/+ (its access rules): commands and STOP over
// MQTT cannot arrive. Said in the status and as an event, once per connection.
void sub_failed(Ctx &x) {
    char text[256];
    snprintf(text, sizeof(text),
             "Connected, but the broker refused the subscription to %s: commands and STOP over MQTT do not "
             "reach the controller. Check the broker's access rules for this user.",
             x.t_set_all);
    set_status(ConnState::connected, text);
    event(PSU_EV_WARNING, "mqtt_subscribe_failed",
          "The MQTT broker refused the subscription to set/+: commands and STOP over MQTT do not work. "
          "Check its access rules.");
}

// Right after a (re)connect: online, the subscriptions, everything published again at once.
// `live` is false when a loss follows in the same batch of events: then only the count and the
// state change, nothing is sent (esp-mqtt would keep it for a later connection).
void on_connected(Ctx &x, int64_t now, bool live) {
    x.connected = true;
    x.was_connected = true;
    x.failure_told = false;
    x.backoff_ms = kBackoffMinMs;
    if (live) {
        publish(x, x.t_status, "online", 6, 1, true);
        g_sub_failed.store(false); // a refusal of an earlier connection does not count now
        const int id = esp_mqtt_client_subscribe_single(x.client, x.t_set_all, 1);
        x.hctx.set_sub_id.store(id);
        if (id < 0) {
            g_sub_failed.store(true);
        }
        x.t_ha_status[0] = '\0';
        subscribe_ha_status(x);
    }
    x.state_timer.reset();
    x.charge_timer.reset();
    x.run_timer.reset();
    x.rec_timer.reset();
    x.disc_done = false;
    x.disc_walking = false;
    mq::Broker br;
    mq::parse_broker(x.cfg.broker, br, nullptr, 0);
    char text[256];
    snprintf(text, sizeof(text), "Connected to the MQTT broker %s:%u as %s; topics under %s/.", br.host.data(),
             static_cast<unsigned>(br.port), g_ids.client_id, x.root);
    lock();
    g_status.state = ConnState::connected;
    snprintf(g_status.text, sizeof(g_status.text), "%s", text);
    g_status.since_ms = now;
    g_status.connects++;
    unlock();
    event(PSU_EV_INFO, "mqtt_connected", text);
}

void on_disconnected(Ctx &x, int64_t now);

// The connection events in the order esp-mqtt raised them.
void replay_conn_events(Ctx &x, int64_t now) {
    ConnEv evs[kConnEvMax];
    lock();
    const size_t n = g_conn_ev_count;
    memcpy(evs, g_conn_ev, sizeof(evs[0]) * n);
    g_conn_ev_count = 0;
    unlock();
    if (x.client == nullptr) {
        return;
    }
    for (size_t k = 0; k < n; k++) {
        if (evs[k] == ConnEv::connected) {
            on_connected(x, now, k + 1 == n); // live only when no loss follows it
        } else {
            on_disconnected(x, now);
        }
    }
}

void on_disconnected(Ctx &x, int64_t now) {
    const bool lost = x.connected;
    x.connected = false;
    char why[160];
    lock();
    snprintf(why, sizeof(why), "%s", g_ev_error[0] != '\0' ? g_ev_error : "The connection to the broker was closed.");
    g_ev_error[0] = '\0';
    unlock();
    x.reconnect_at_ms = now + x.backoff_ms;
    char text[200];
    snprintf(text, sizeof(text), "%s Trying again in %lu s.", why, static_cast<unsigned long>(x.backoff_ms / 1000));
    set_status(ConnState::error, text);
    if (lost) {
        char ev[220];
        snprintf(ev, sizeof(ev), "The connection to the MQTT broker was lost: %s", why);
        event(PSU_EV_WARNING, "mqtt_disconnected", ev);
        x.failure_told = true;
    } else if (!x.failure_told) {
        char ev[220];
        snprintf(ev, sizeof(ev), "Cannot connect to the MQTT broker: %s", why);
        event(PSU_EV_WARNING, "mqtt_failed", ev);
        x.failure_told = true;
    }
    x.backoff_ms = x.backoff_ms * 2 > kBackoffMaxMs ? kBackoffMaxMs : x.backoff_ms * 2;
}

// Starts or resumes connecting when it is time and the Wi-Fi is there.
void connect_step(Ctx &x, int64_t now) {
    if (x.client == nullptr || x.connected) {
        return;
    }
    if (!wifi_up()) {
        lock();
        const bool told = g_status.state == ConnState::waiting_wifi;
        unlock();
        if (!told) {
            set_status(ConnState::waiting_wifi, "Waiting for the Wi-Fi connection: the broker is reached through it.");
        }
        if (x.client_started && x.reconnect_at_ms > now) {
            x.reconnect_at_ms = now; // as soon as the Wi-Fi is back, not after the back-off
        }
        return;
    }
    if (!x.client_started) {
        char text[200];
        snprintf(text, sizeof(text), "Connecting to %s.", x.cfg.broker);
        set_status(ConnState::connecting, text);
        if (esp_mqtt_client_start(x.client) == ESP_OK) {
            x.client_started = true;
            x.reconnect_at_ms = -1;
        } else {
            x.reconnect_at_ms = now + x.backoff_ms;
            set_status(ConnState::error, "The MQTT client could not start (out of memory?). Trying again.");
        }
        return;
    }
    if (x.reconnect_at_ms >= 0 && now >= x.reconnect_at_ms) {
        x.reconnect_at_ms = -1;
        char text[200];
        snprintf(text, sizeof(text), "Connecting to %s.", x.cfg.broker);
        set_status(ConnState::connecting, text);
        esp_mqtt_client_reconnect(x.client); // only while it waits to reconnect; else it is on its way
    }
}

// --- configuration changes ------------------------------------------------------------------------

bool same_connection(const Config &a, const Config &b) {
    return a.enabled == b.enabled && strcmp(a.broker, b.broker) == 0 && strcmp(a.user, b.user) == 0 &&
           strcmp(a.password, b.password) == 0 && strcmp(a.root, b.root) == 0;
}

void apply_config(Ctx &x, const Config &next, bool ca_changed) {
    const Config prev = x.cfg;
    const bool reconnect = !same_connection(prev, next) || ca_changed;
    if (x.connected) {
        // Discovery off, MQTT off or another prefix: every config is removed before anything else.
        const bool disc_now = next.enabled && next.discovery;
        if (prev.discovery && (!disc_now || strcmp(prefix_of(prev), prefix_of(next)) != 0)) {
            discovery_remove_all(x, prev);
        }
        if (reconnect) {
            if (!next.enabled || strcmp(root_of(prev, g_ids), root_of(next, g_ids)) == 0) {
                // MQTT off, or another broker, user or certificate: "offline" on the broker we leave
                // (a clean disconnect sends no last will), so it does not show "online" for ever.
                publish(x, x.t_status, "offline", 7, 1, true);
            } else {
                // A new root: the retained topics under the old one are cleared.
                const char *const old[] = {x.t_status, x.t_state, x.t_charge, x.t_run, x.t_rec};
                for (const char *t : old) {
                    publish(x, t, "", 0, 1, true);
                }
            }
            drain(x, kDrainMs);
        }
    }
    take_incoming(x, time_ms_since_boot()); // what came meanwhile, with the settings it came for
    x.cfg = next;
    if (reconnect) {
        destroy_client(x);
        if (ca_changed) {
            lock(); // the old client used x.ca until it was destroyed
            memcpy(x.ca, g_ca, kCaMax + 1);
            unlock();
        }
        if (!next.enabled) {
            set_status(ConnState::off, "MQTT is off.");
        } else if (create_client(x)) {
            set_status(ConnState::connecting, "Connecting.");
        }
        return;
    }
    // Discovery, the prefix or commands: the same connection.
    if (x.connected) {
        subscribe_ha_status(x);
        x.disc_done = false; // walked again (the digest covers commands; this covers the rest)
    }
}

void task(void *arg) {
    (void)arg;
    Ctx &x = *g_ctx;
    // From the oldest event in the ring: those raised at boot (a charge or program not resumed, an
    // unknown model) are published too; the 5-minute age rule skips anything older.
    x.ev_cursor = 0;
    int64_t wait_ms = kTickMs;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms > 0 ? wait_ms : 1));
        int64_t now = time_ms_since_boot();
        // Commands first (STOP above all), before anything that may wait for the network.
        bool busy = take_incoming(x, now);
        // A new configuration from PUT /api/mqtt.
        bool have_cfg = false;
        bool ca_changed = false;
        Config next;
        lock();
        if (g_cfg_pending) {
            next = g_cfg;
            g_cfg_pending = false;
            have_cfg = true;
            if (g_ca_gen != x.ca_gen) {
                ca_changed = true;
                x.ca_gen = g_ca_gen;
            }
        }
        unlock();
        if (have_cfg) {
            apply_config(x, next, ca_changed); // a new certificate always makes a new client
            now = time_ms_since_boot();
        }
        // Connection events from esp-mqtt's handler, in their order.
        replay_conn_events(x, now);
        if (x.connected && g_sub_failed.exchange(false)) {
            sub_failed(x);
        }
        connect_step(x, now);
        if (x.connected) {
            ui_url(x.ui, sizeof(x.ui));
            psu_service_mqtt_view(x.view);
            busy = take_incoming(x, now) || busy; // a birth or command that came with the connect
            publish_payloads(x, now);
            if (x.cfg.discovery) {
                discovery_step(x);
                busy = busy || x.disc_walking;
            }
            busy = publish_events(x, now) || busy;
        }
        // Events while away: published after the reconnect (up to 5 min old), or skipped.
        psu_service_set_mqtt(x.cfg.enabled, x.connected);
        wait_ms = busy ? kBusyTickMs : kTickMs;
    }
}

// --- the PUT ----------------------------------------------------------------------------------

bool only_keys(const cJSON *obj, const char *const *keys, size_t nkeys, char *err, size_t err_len) {
    for (const cJSON *it = obj->child; it != nullptr; it = it->next) {
        bool known = false;
        for (size_t k = 0; k < nkeys; k++) {
            if (it->string != nullptr && strcmp(it->string, keys[k]) == 0) {
                known = true;
            }
        }
        if (!known) {
            snprintf(err, err_len, "Unknown field \"%.40s\".", it->string != nullptr ? it->string : "");
            return false;
        }
    }
    return true;
}

bool get_bool(const cJSON *body, const char *key, bool &out, char *err, size_t err_len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, key);
    if (v == nullptr) {
        return true;
    }
    if (!cJSON_IsBool(v)) {
        snprintf(err, err_len, "\"%s\" must be true or false.", key);
        return false;
    }
    out = cJSON_IsTrue(v);
    return true;
}

// A text field: absent keeps the value; `present` tells whether it was given.
bool get_text(const cJSON *body, const char *key, const char *&out, bool &present, char *err, size_t err_len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, key);
    present = v != nullptr;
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

// The broker's CA certificate as PEM: one or more certificates that mbedTLS can read.
bool check_ca(const char *pem, char *err, size_t err_len) {
    const size_t n = strlen(pem);
    if (n > kCaMax) {
        snprintf(err, err_len, "The CA certificate is longer than %u characters.", static_cast<unsigned>(kCaMax));
        return false;
    }
    if (strstr(pem, "-----BEGIN CERTIFICATE-----") == nullptr || strstr(pem, "-----END CERTIFICATE-----") == nullptr) {
        snprintf(err, err_len,
                 "The CA certificate must be PEM text, from -----BEGIN CERTIFICATE----- to -----END CERTIFICATE-----.");
        return false;
    }
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    const int r = mbedtls_x509_crt_parse(&crt, reinterpret_cast<const unsigned char *>(pem), n + 1);
    mbedtls_x509_crt_free(&crt);
    if (r != 0) {
        snprintf(err, err_len, "The CA certificate could not be read (mbedTLS -0x%04X): paste the whole PEM text.",
                 static_cast<unsigned>(-r));
        return false;
    }
    return true;
}

// "MQTT: off → on; commands: off → on" for mqtt_changed.
void describe_change(const Config &a, const Config &b, bool password, bool ca, char *out, size_t len) {
    size_t n = 0;
    out[0] = '\0';
    auto part = [&](const char *text) {
        if (n < len) {
            n += snprintf(out + n, len - n, "%s%s", n > 0 ? "; " : "", text);
        }
    };
    auto onoff = [](bool v) { return v ? "on" : "off"; };
    char t[180];
    if (a.enabled != b.enabled) {
        snprintf(t, sizeof(t), "%s \xE2\x86\x92 %s", onoff(a.enabled), onoff(b.enabled));
        part(t);
    }
    if (strcmp(a.broker, b.broker) != 0) {
        snprintf(t, sizeof(t), "broker %s", b.broker[0] != '\0' ? b.broker : "(none)");
        part(t);
    }
    if (strcmp(a.user, b.user) != 0) {
        part("user name changed");
    }
    if (password) {
        part(b.password[0] != '\0' ? "password changed" : "password removed");
    }
    if (ca) {
        part("CA certificate changed");
    }
    if (strcmp(a.root, b.root) != 0) {
        snprintf(t, sizeof(t), "topic root %s", b.root[0] != '\0' ? b.root : "back to the default");
        part(t);
    }
    if (strcmp(prefix_of(a), prefix_of(b)) != 0) {
        snprintf(t, sizeof(t), "discovery prefix %s", prefix_of(b));
        part(t);
    }
    if (a.discovery != b.discovery) {
        snprintf(t, sizeof(t), "Home Assistant discovery %s \xE2\x86\x92 %s", onoff(a.discovery), onoff(b.discovery));
        part(t);
    }
    if (a.commands != b.commands) {
        snprintf(t, sizeof(t), "commands %s \xE2\x86\x92 %s", onoff(a.commands), onoff(b.commands));
        part(t);
    }
}

} // namespace

// ------------------------------------------------------------------------------------------------

bool mqtt_start(void) {
    if (g_started) {
        return true;
    }
    g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    g_in_q = xQueueCreateStatic(kInQueue, sizeof(Incoming), g_in_q_storage, &g_in_q_buf);
    g_ids = make_ids();
    g_cfg = load_config();
    g_ca = static_cast<char *>(mem_calloc_ext(1, kCaMax + 1));
    void *mem = mem_calloc_ext(1, sizeof(Ctx));
    char *ca_copy = static_cast<char *>(mem_calloc_ext(1, kCaMax + 1));
    if (g_ca == nullptr || mem == nullptr || ca_copy == nullptr) {
        ESP_LOGW(TAG, "no memory for MQTT: it stays off");
        free(g_ca);
        free(mem);
        free(ca_copy);
        g_ca = nullptr;
        return false;
    }
    size_t ca_len = kCaMax;
    if (!store_get_blob(kNs, kKeyCa, g_ca, &ca_len)) {
        ca_len = 0;
    }
    g_ca[ca_len] = '\0';
    g_ctx = new (mem) Ctx();
    g_ctx->ca = ca_copy;
    memcpy(g_ctx->ca, g_ca, kCaMax + 1);
    g_ca_gen = 1;
    g_ctx->ca_gen = 1;
    g_cfg_pending = true; // the task connects when the saved settings say so
    g_started = true;
    if (xTaskCreateWithCaps(task, "mqtt", kTaskStack, nullptr, kTaskPriority, &g_task, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(task, "mqtt", kTaskStack, nullptr, kTaskPriority, &g_task) != pdPASS) {
        ESP_LOGW(TAG, "MQTT task could not start: MQTT stays off");
        g_task = nullptr;
        g_started = false;
        return false;
    }
    ESP_LOGI(TAG, "MQTT %s %s, discovery %s, commands %s", g_cfg.enabled ? "on," : "off,", g_cfg.broker,
             g_cfg.discovery ? "on" : "off", g_cfg.commands ? "on" : "off");
    return true;
}

cJSON *mqtt_json(void) {
    Config c;
    Status st;
    bool ca_set = false;
    if (g_mtx != nullptr) {
        lock();
        c = g_cfg;
        st = g_status;
        ca_set = g_ca != nullptr && g_ca[0] != '\0';
        unlock();
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON_AddBoolToObject(o, "enabled", c.enabled);
    cJSON_AddStringToObject(o, "broker", c.broker);
    cJSON_AddStringToObject(o, "user", c.user);
    cJSON_AddBoolToObject(o, "password_set", c.password[0] != '\0');
    cJSON_AddBoolToObject(o, "ca_set", ca_set);
    cJSON_AddStringToObject(o, "root", root_of(c, g_ids));
    cJSON_AddStringToObject(o, "root_default", g_ids.default_root);
    cJSON_AddStringToObject(o, "prefix", prefix_of(c));
    cJSON_AddBoolToObject(o, "discovery", c.discovery);
    cJSON_AddBoolToObject(o, "commands", c.commands);
    cJSON_AddStringToObject(o, "client_id", g_ids.client_id);
    cJSON_AddStringToObject(o, "device_id", g_ids.device_id);
    cJSON *s = cJSON_AddObjectToObject(o, "status");
    cJSON_AddStringToObject(s, "state", g_started ? conn_state_name(st.state) : "off");
    cJSON_AddStringToObject(s, "text", g_started ? st.text : "MQTT is not running (see the boot log).");
    if (st.since_ms >= 0) {
        cJSON_AddNumberToObject(s, "since_ms", static_cast<double>(st.since_ms));
    } else {
        cJSON_AddNullToObject(s, "since_ms");
    }
    cJSON *n = cJSON_AddObjectToObject(o, "counts");
    cJSON_AddNumberToObject(n, "published", st.published);
    cJSON_AddNumberToObject(n, "commands", st.commands);
    cJSON_AddNumberToObject(n, "refused", st.refused);
    cJSON_AddNumberToObject(n, "connects", st.connects);
    return o;
}

cJSON *mqtt_backup_json(void) {
    Config c;
    if (g_mtx != nullptr) {
        lock();
        c = g_cfg;
        unlock();
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON_AddBoolToObject(o, "enabled", c.enabled);
    cJSON_AddStringToObject(o, "broker", c.broker);
    cJSON_AddStringToObject(o, "user", c.user);
    cJSON_AddStringToObject(o, "root", c.root);
    cJSON_AddStringToObject(o, "prefix", c.prefix);
    cJSON_AddBoolToObject(o, "discovery", c.discovery);
    cJSON_AddBoolToObject(o, "commands", c.commands);
    return o;
}

void mqtt_brief(mqtt_brief_t *out) {
    memset(out, 0, sizeof(*out));
    if (g_mtx == nullptr) {
        return;
    }
    lock();
    out->enabled = g_cfg.enabled;
    out->connected = g_started && g_status.state == ConnState::connected;
    mq::topic(root_of(g_cfg, g_ids), mq::Topic::event, out->event_topic, sizeof(out->event_topic));
    unlock();
}

int mqtt_put(const cJSON *body, char *err, size_t err_len) {
    if (!g_started || g_mtx == nullptr) {
        snprintf(err, err_len, "MQTT is not running (see the boot log).");
        return 409;
    }
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "Send a JSON object.");
        return 422;
    }
    static const char *const kKeys[] = {"enabled", "broker", "user", "password", "ca",
                                        "root",    "prefix", "discovery", "commands"};
    if (!only_keys(body, kKeys, sizeof(kKeys) / sizeof(kKeys[0]), err, err_len)) {
        return 422;
    }
    lock();
    const Config before = g_cfg;
    unlock();
    Config c = before;
    if (!get_bool(body, "enabled", c.enabled, err, err_len) || !get_bool(body, "discovery", c.discovery, err, err_len) ||
        !get_bool(body, "commands", c.commands, err, err_len)) {
        return 422;
    }
    const char *broker = nullptr, *user = nullptr, *password = nullptr, *ca = nullptr, *root = nullptr,
               *prefix = nullptr;
    bool has_broker = false, has_user = false, has_password = false, has_ca = false, has_root = false,
         has_prefix = false;
    if (!get_text(body, "broker", broker, has_broker, err, err_len) || !get_text(body, "user", user, has_user, err, err_len) ||
        !get_text(body, "password", password, has_password, err, err_len) ||
        !get_text(body, "ca", ca, has_ca, err, err_len) || !get_text(body, "root", root, has_root, err, err_len) ||
        !get_text(body, "prefix", prefix, has_prefix, err, err_len)) {
        return 422;
    }
    mq::Broker br;
    if (has_broker) {
        if (broker[0] != '\0' && !mq::parse_broker(broker, br, err, err_len)) {
            return 422;
        }
        snprintf(c.broker, sizeof(c.broker), "%s", broker);
    }
    if (has_user) {
        if (!mq::check_user(user, err, err_len)) {
            return 422;
        }
        snprintf(c.user, sizeof(c.user), "%s", user);
    }
    if (has_password) {
        if (!mq::check_password(password, err, err_len)) {
            return 422;
        }
        snprintf(c.password, sizeof(c.password), "%s", password);
    }
    if (has_root) {
        if (root[0] != '\0' && !mq::check_root(root, err, err_len, "topic root")) {
            return 422;
        }
        snprintf(c.root, sizeof(c.root), "%s", root);
    }
    if (has_prefix) {
        if (prefix[0] != '\0' && !mq::check_root(prefix, err, err_len, "discovery prefix")) {
            return 422;
        }
        // The default is stored as "" so it follows a later change of the default.
        snprintf(c.prefix, sizeof(c.prefix), "%s", strcmp(prefix, ha::kDefaultPrefix) == 0 ? "" : prefix);
    }
    if (has_ca && ca[0] != '\0' && !check_ca(ca, err, err_len)) {
        return 422;
    }
    if (c.enabled && !mq::parse_broker(c.broker, br, nullptr, 0)) {
        snprintf(err, err_len, "Enter the broker's address first, such as mqtt://192.168.1.10.");
        return 422;
    }
    if (strcmp(root_of(c, g_ids), prefix_of(c)) == 0) {
        snprintf(err, err_len, "The topic root and the discovery prefix must differ.");
        return 422;
    }
    // The password, the certificate, then the settings. When a later write fails, the earlier ones
    // are put back as they were, so "nothing was changed" is true (as far as NVS can write at all).
    const bool pw_changed = has_password && strcmp(before.password, c.password) != 0;
    auto save_password = [](const char *pw) {
        return pw[0] != '\0' ? store_set_str(kNs, kKeyPass, pw) : store_erase(kNs, kKeyPass);
    };
    auto save_ca = [](const char *pem) {
        return pem[0] != '\0' ? store_set_blob(kNs, kKeyCa, pem, strlen(pem)) : store_erase(kNs, kKeyCa);
    };
    bool ca_changed = false;
    char *old_ca = nullptr; // PSRAM copy of the stored certificate, for the roll-back
    if (has_ca) {
        lock();
        ca_changed = strcmp(g_ca, ca) != 0;
        unlock();
        if (ca_changed) {
            old_ca = static_cast<char *>(mem_calloc_ext(1, kCaMax + 1));
            if (old_ca == nullptr) {
                snprintf(err, err_len, "Out of memory.");
                return 500;
            }
            lock();
            memcpy(old_ca, g_ca, kCaMax + 1);
            unlock();
        }
    }
    bool ok = !pw_changed || save_password(c.password);
    const bool pw_written = pw_changed && ok;
    bool ca_written = false;
    if (ok && ca_changed) {
        ok = save_ca(ca);
        ca_written = ok;
    }
    if (ok) {
        ok = save_config(c);
    }
    if (!ok) {
        if (pw_written) {
            save_password(before.password);
        }
        if (ca_written) {
            save_ca(old_ca);
        }
    }
    free(old_ca);
    if (!ok) {
        snprintf(err, err_len, "The settings could not be saved (NVS); nothing was changed.");
        return 500;
    }
    lock();
    g_cfg = c;
    g_cfg_pending = true;
    if (ca_changed) {
        snprintf(g_ca, kCaMax + 1, "%s", ca);
        g_ca_gen++;
    }
    unlock();
    if (g_task != nullptr) {
        xTaskNotifyGive(g_task);
    }
    char what[200];
    describe_change(before, c, pw_changed, ca_changed, what, sizeof(what));
    if (what[0] != '\0') {
        char text[220];
        snprintf(text, sizeof(text), "MQTT: %s.", what); // "MQTT: off → on; commands off → on."
        event(PSU_EV_INFO, "mqtt_changed", text);
    }
    return 200;
}
